/* Fase 3: shaders de cálculo. Tres pruebas, de menos a más:
 *   simple      cada hilo escribe su número (solo un SSBO)
 *   completo    SSBO de entrada y salida, UBO, constantes de empuje y grid 2D
 *   compartida  memoria compartida y barrera
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./calculo [simple|completo|compartida]
 * (TVK_DEBUG_SHADER=1 enseña el NIR y el código generado) */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <ucontext.h>
#include <signal.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "simple.spv.h"
#include "completo.spv.h"
#include "compartida.spv.h"

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

static VkDevice dev;
static VkQueue q;
static VkPhysicalDeviceMemoryProperties mp;
static VkCommandPool pool;

struct buf { VkBuffer b; VkDeviceMemory m; uint32_t *p; };

static struct buf
buffer(VkDeviceSize tam, VkBufferUsageFlags uso)
{
   struct buf r;
   uint32_t t = 0;
   for (; t < mp.memoryTypeCount; t++)
      if ((mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
          !(mp.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
         break;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = tam, .usage = uso }, NULL, &r.b));
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = tam, .memoryTypeIndex = t }, NULL, &r.m));
   MIRA(vkBindBufferMemory(dev, r.b, r.m, 0));
   MIRA(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, (void **)&r.p));
   return r;
}

static int
prueba(const char *nombre, const uint32_t *spv, size_t spv_tam)
{
   const uint32_t N = 1000, ANCHO = 256;   /* completo: 4 filas de 256 (grid 4×4) */
   struct buf a = buffer(4096 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf b = buffer(4096 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf u = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   for (uint32_t i = 0; i < 4096; i++) { a.p[i] = i * 7 + 3; b.p[i] = 0xdeadbeef; }
   u.p[0] = 5; u.p[1] = 1000;
   const uint32_t pc[3] = { 0x5a5a5a5a, N, ANCHO };

   VkDescriptorSetLayoutBinding binds[3] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds },
        NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc) } },
        NULL, &pl));
   VkShaderModule sm;
   MIRA(vkCreateShaderModule(dev, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spv_tam, .pCode = spv }, NULL, &sm));
   VkPipeline pipe;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
        .layout = pl }, NULL, &pipe));

   VkDescriptorPool dp;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 } } }, NULL, &dp));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   VkDescriptorBufferInfo bi[3] = { { a.b, 0, VK_WHOLE_SIZE }, { b.b, 0, VK_WHOLE_SIZE }, { u.b, 0, 256 } };
   VkWriteDescriptorSet w[3];
   for (int i = 0; i < 3; i++)
      w[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds,
         .dstBinding = i, .descriptorCount = 1, .descriptorType = binds[i].descriptorType,
         .pBufferInfo = &bi[i] };
   vkUpdateDescriptorSets(dev, 3, w, 0, NULL);

   VkCommandBuffer cb;
   MIRA(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 }, &cb));
   MIRA(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
   struct buf ind = buffer(64, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   ind.p[0] = ind.p[1] = ind.p[2] = 0;
   if (!strcmp(nombre, "completo"))
      vkCmdDispatch(cb, ANCHO / 64, 4, 1);
   else if (!strcmp(nombre, "indirecto")) {
      /* los argumentos los escribe la gráfica en el mismo command buffer */
      const uint32_t args[3] = { ANCHO / 64, 4, 1 };
      vkCmdUpdateBuffer(cb, ind.b, 0, sizeof(args), args);
      vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                           0, 0, NULL, 0, NULL, 0, NULL);
      vkCmdDispatchIndirect(cb, ind.b, 0);
   } else
      vkCmdDispatch(cb, 16, 1, 1);
   MIRA(vkEndCommandBuffer(cb));

   VkFence f;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
   MIRA(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull));

   uint32_t mal = 0, primero = UINT32_MAX, total = 0;
   for (uint32_t i = 0; i < 1024; i++) {
      uint32_t esperado;
      if (!strcmp(nombre, "simple"))
         esperado = i;
      else if (!strcmp(nombre, "completo") || !strcmp(nombre, "indirecto"))
         esperado = i < N ? ((a.p[i] * 5 + 1000) ^ 0x5a5a5a5a) : 0xdeadbeef;
      else
         esperado = a.p[(i & ~63u) + 63 - (i & 63)];
      total++;
      if (b.p[i] != esperado) { if (primero == UINT32_MAX) primero = i; mal++; }
   }
   printf("%-10s ", nombre);
   if (mal)
      printf("MAL: %u de %u (primera %u: 0x%08x; b[0..3] = %08x %08x %08x %08x)\n", mal, total, primero,
             b.p[primero], b.p[0], b.p[1], b.p[2], b.p[3]);
   else
      printf("bien (%u valores)\n", total);

   vkDestroyFence(dev, f, NULL);
   vkDestroyPipeline(dev, pipe, NULL);
   vkDestroyShaderModule(dev, sm, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorPool(dev, dp, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   struct buf *bs[] = { &a, &b, &u };
   for (int i = 0; i < 3; i++) { vkDestroyBuffer(dev, bs[i]->b, NULL); vkFreeMemory(dev, bs[i]->m, NULL); }
   vkDestroyBuffer(dev, ind.b, NULL);
   vkFreeMemory(dev, ind.m, NULL);
   return mal != 0;
}

/* Sin gdb en el Mac: la pila al caerse, para traducirla con addr2line en el PC de desarrollo */
static void
al_caer_ctx(int sig, siginfo_t *si, void *ctx)
{
   /* si saltó a un puntero nulo, la dirección de vuelta está en lo alto de la pila */
   ucontext_t *uc = ctx;
   void **sp = (void **)uc->uc_mcontext.gregs[REG_RSP];
   for (int i = 0; i < 6; i++) {
      Dl_info di;
      if (dladdr(sp[i], &di) && di.dli_fname)
         fprintf(stderr, "  pila[%d] %s +0x%lx\n", i, di.dli_fname,
                 (unsigned long)((char *)sp[i] - (char *)di.dli_fbase));
   }
   fprintf(stderr, "  rip %p\n", (void *)uc->uc_mcontext.gregs[REG_RIP]);
}

static void
al_caer(int sig)
{
   void *pila[32];
   int n = backtrace(pila, 32);
   fprintf(stderr, "señal %d, pila:\n", sig);
   backtrace_symbols_fd(pila, n, 2);
   _exit(128 + sig);
}

int
main(int argc, char **argv)
{
   struct sigaction sa = { .sa_flags = SA_SIGINFO | SA_RESETHAND };
   sa.sa_sigaction = al_caer_ctx;
   sigaction(SIGSEGV, &sa, NULL);
   signal(SIGABRT, al_caer);
   VkInstance inst;
   MIRA(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){ .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                  .apiVersion = VK_API_VERSION_1_0 } }, NULL, &inst));
   uint32_t n = 1; VkPhysicalDevice pd;
   vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (!n) { fprintf(stderr, "sin dispositivos\n"); return 1; }
   vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   float prio = 1;
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio } },
        NULL, &dev));
   vkGetDeviceQueue(dev, 0, 0, &q);
   MIRA(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
        NULL, &pool));

   int fallos = 0;
   const char *solo = argc > 1 ? argv[1] : NULL;
   if (!solo || !strcmp(solo, "simple")) fallos += prueba("simple", simple, sizeof(simple));
   if (!solo || !strcmp(solo, "completo")) fallos += prueba("completo", completo, sizeof(completo));
   if (!solo || !strcmp(solo, "compartida")) fallos += prueba("compartida", compartida, sizeof(compartida));
   if (!solo || !strcmp(solo, "indirecto")) fallos += prueba("indirecto", completo, sizeof(completo));

   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf("RESULTADO: %s\n", fallos ? "hay fallos" : "todo bien");
   return fallos != 0;
}
