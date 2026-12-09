/* Fase 2, prueba de bajo nivel (sin Vulkan): primera orden a la GeForce 320M.
 * Abre un canal, crea el objeto M2MF (motor de copias de Tesla) y copia 1 MiB RAM → VRAM → RAM.
 * Compilar con vulkan/tesla/tvk_drm.c (ver pruebas/compilar-pruebas.sh). */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "tvk_drm.h"
#include "drm-uapi/nouveau_drm.h"

#define SUBC_M2MF 5
#define M2MF_HANDLE 0xbeef5039

static uint32_t *p;
static unsigned n;

static void
copia(const struct tvk_bo *src, const struct tvk_bo *dst, uint32_t size)
{
   uint64_t s = src->offset, d = dst->offset;
   while (size) {
      uint32_t bytes = size < (1u << 17) ? size : (1u << 17);
      p[n++] = tvk_pkhdr(SUBC_M2MF, 0x0238, 2);   /* OFFSET_IN_HIGH, OFFSET_OUT_HIGH */
      p[n++] = s >> 32;
      p[n++] = d >> 32;
      p[n++] = tvk_pkhdr(SUBC_M2MF, 0x030c, 2);   /* OFFSET_IN, OFFSET_OUT */
      p[n++] = (uint32_t)s;
      p[n++] = (uint32_t)d;
      p[n++] = tvk_pkhdr(SUBC_M2MF, 0x031c, 4);   /* LINE_LENGTH_IN, LINE_COUNT, FORMAT, BUFFER_NOTIFY */
      p[n++] = bytes;
      p[n++] = 1;
      p[n++] = 0x101;
      p[n++] = 0;
      s += bytes; d += bytes; size -= bytes;
   }
}

int
main(void)
{
   int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
   if (fd < 0) { perror("renderD128"); return 1; }

   uint64_t chipset = 0;
   tvk_drm_getparam(fd, NOUVEAU_GETPARAM_CHIPSET_ID, &chipset);
   printf("chipset NV%02lX\n", (unsigned long)chipset);

   struct tvk_channel chan;
   int ret = tvk_channel_new(fd, &chan);
   if (ret) { fprintf(stderr, "CHANNEL_ALLOC: %s\n", strerror(-ret)); return 1; }
   printf("canal %u (órdenes en dominios 0x%x)\n", chan.id, chan.pushbuf_domains);

   ret = tvk_channel_object_new(&chan, M2MF_HANDLE, 0x5039);
   if (ret) { fprintf(stderr, "objeto M2MF: %s\n", strerror(-ret)); return 1; }
   printf("objeto M2MF creado\n");

   const uint32_t TAM = 1 << 20;
   struct tvk_bo cmd, a, v, b;
   uint32_t cmd_dom = (chan.pushbuf_domains & NOUVEAU_GEM_DOMAIN_GART) ? NOUVEAU_GEM_DOMAIN_GART
                                                                     : NOUVEAU_GEM_DOMAIN_VRAM;
   if (tvk_bo_new(fd, 65536, 0x10000, cmd_dom, 0, 0, &cmd) ||
       tvk_bo_new(fd, TAM, 0x10000, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &a) ||
       tvk_bo_new(fd, TAM, 0x10000, NOUVEAU_GEM_DOMAIN_VRAM, 0, 0, &v) ||
       tvk_bo_new(fd, TAM, 0x10000, NOUVEAU_GEM_DOMAIN_GART, 0, 0, &b)) {
      fprintf(stderr, "GEM_NEW falló\n");
      return 1;
   }
   printf("BOs: órdenes 0x%lx, origen 0x%lx (RAM), intermedio 0x%lx (VRAM), destino 0x%lx (RAM)\n",
          (unsigned long)cmd.offset, (unsigned long)a.offset, (unsigned long)v.offset,
          (unsigned long)b.offset);

   if (tvk_bo_map(fd, &cmd) || tvk_bo_map(fd, &a) || tvk_bo_map(fd, &b)) {
      fprintf(stderr, "mmap falló\n");
      return 1;
   }
   uint32_t *pa = a.map, *pb = b.map;
   for (uint32_t i = 0; i < TAM / 4; i++) {
      pa[i] = i * 2654435761u ^ 0x5a5a5a5a;
      pb[i] = 0xdeadbeef;
   }

   p = cmd.map;
   n = 0;
   p[n++] = tvk_pkhdr(SUBC_M2MF, 0x0000, 1);      /* objeto del subcanal */
   p[n++] = M2MF_HANDLE;
   p[n++] = tvk_pkhdr(SUBC_M2MF, 0x0180, 3);      /* DMA_NOTIFY, DMA_BUFFER_IN, DMA_BUFFER_OUT */
   p[n++] = TVK_NOTIFIER;
   p[n++] = TVK_CTXDMA_VRAM;
   p[n++] = TVK_CTXDMA_VRAM;
   p[n++] = tvk_pkhdr(SUBC_M2MF, 0x0200, 1);      /* LINEAR_IN */
   p[n++] = 1;
   p[n++] = tvk_pkhdr(SUBC_M2MF, 0x021c, 1);      /* LINEAR_OUT */
   p[n++] = 1;
   copia(&a, &v, TAM);
   copia(&v, &b, TAM);

   struct tvk_submit_bo bos[] = { { &a, false }, { &v, true }, { &b, true } };
   struct tvk_push_entry push = { &cmd, 0, n * 4 };
   ret = tvk_channel_submit(&chan, &push, 1, bos, 3);
   if (ret) { fprintf(stderr, "GEM_PUSHBUF: %s\n", strerror(-ret)); return 1; }
   printf("enviadas %u palabras; esperando...\n", n);

   ret = tvk_bo_wait(fd, &b, true, false);
   if (ret) { fprintf(stderr, "CPU_PREP: %s\n", strerror(-ret)); return 1; }

   uint32_t mal = 0, primero = UINT32_MAX;
   for (uint32_t i = 0; i < TAM / 4; i++)
      if (pb[i] != (i * 2654435761u ^ 0x5a5a5a5a)) {
         if (primero == UINT32_MAX) primero = i;
         mal++;
      }
   if (mal)
      printf("RESULTADO: MAL, %u palabras distintas (la primera en %u: 0x%08x)\n", mal, primero,
             pb[primero]);
   else
      printf("RESULTADO: bien, 1 MiB copiado RAM → VRAM → RAM por la gráfica\n");

   tvk_bo_free(fd, &cmd); tvk_bo_free(fd, &a); tvk_bo_free(fd, &v); tvk_bo_free(fd, &b);
   tvk_channel_free(&chan);
   close(fd);
   return mal != 0;
}
