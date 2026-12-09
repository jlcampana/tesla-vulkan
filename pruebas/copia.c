/* Fase 2 con la API Vulkan: command buffers con vkCmdUpdateBuffer, vkCmdFillBuffer y vkCmdCopyBuffer
 * (RAM → VRAM → RAM), enviados con vkQueueSubmit y una valla; se comprueba el resultado en la CPU.
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./copia */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;

static uint32_t
tipo(VkMemoryPropertyFlags quiero, VkMemoryPropertyFlags no)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((mp.memoryTypes[i].propertyFlags & quiero) == quiero &&
          !(mp.memoryTypes[i].propertyFlags & no))
         return i;
   fprintf(stderr, "no hay tipo de memoria 0x%x\n", quiero);
   exit(1);
}

static VkBuffer
buffer(VkDeviceSize tam, uint32_t t, VkDeviceMemory *mem)
{
   VkBuffer b;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = tam, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT },
        NULL, &b));
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = tam, .memoryTypeIndex = t }, NULL, mem));
   MIRA(vkBindBufferMemory(dev, b, *mem, 0));
   return b;
}

static double
ahora(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec + ts.tv_nsec / 1e9;
}

int
main(void)
{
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
   VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

   const VkDeviceSize TAM = 8 << 20;
   uint32_t ram = tipo(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   uint32_t vram = tipo(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
   VkDeviceMemory ma, mv, mb;
   VkBuffer a = buffer(TAM, ram, &ma), v = buffer(TAM, vram, &mv), b = buffer(TAM, ram, &mb);

   uint32_t *pa, *pb;
   MIRA(vkMapMemory(dev, ma, 0, VK_WHOLE_SIZE, 0, (void **)&pa));
   MIRA(vkMapMemory(dev, mb, 0, VK_WHOLE_SIZE, 0, (void **)&pb));
   for (uint32_t i = 0; i < TAM / 4; i++) { pa[i] = i * 2654435761u; pb[i] = 0xdeadbeef; }

   VkCommandPool pool;
   MIRA(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO },
        NULL, &pool));
   VkCommandBuffer cb;
   MIRA(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 }, &cb));

   /* a (RAM) → v (VRAM); encima, en v: UpdateBuffer de 4 palabras en 1 MiB y Fill de 64 KiB en 2 MiB;
    * v → b (RAM) */
   const uint32_t datos[4] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444 };
   MIRA(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
   vkCmdCopyBuffer(cb, a, v, 1, &(VkBufferCopy){ 0, 0, TAM });
   vkCmdUpdateBuffer(cb, v, 1 << 20, sizeof(datos), datos);
   vkCmdFillBuffer(cb, v, 2 << 20, 65536, 0xcafef00d);
   vkCmdCopyBuffer(cb, v, b, 1, &(VkBufferCopy){ 0, 0, TAM });
   MIRA(vkEndCommandBuffer(cb));

   VkFence f;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &f));
   double t0 = ahora();
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
   MIRA(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull));
   double t = ahora() - t0;

   uint32_t mal = 0, primero = UINT32_MAX;
   for (uint32_t i = 0; i < TAM / 4; i++) {
      uint32_t esperado = i * 2654435761u;
      if (i >= (1 << 20) / 4 && i < (1 << 20) / 4 + 4) esperado = datos[i - (1 << 20) / 4];
      if (i >= (2 << 20) / 4 && i < ((2 << 20) + 65536) / 4) esperado = 0xcafef00d;
      if (pb[i] != esperado) { if (primero == UINT32_MAX) primero = i; mal++; }
   }
   printf("8 MiB RAM→VRAM→RAM + UpdateBuffer + FillBuffer en %.1f ms (%.0f MB/s de copia)\n",
          t * 1000, 2 * TAM / t / 1e6);
   if (mal)
      printf("RESULTADO: MAL, %u palabras (primera %u: 0x%08x)\n", mal, primero, pb[primero]);
   else
      printf("RESULTADO: todo bien\n");

   /* Otra vez el mismo command buffer (reenvío) */
   memset(pb, 0, TAM);
   MIRA(vkResetFences(dev, 1, &f));
   MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cb }, f));
   MIRA(vkWaitForFences(dev, 1, &f, VK_TRUE, 5000000000ull));
   printf("reenvío: %s\n", pb[0] == 0 && pb[1] == 2654435761u ? "bien" : "MAL");

   vkDestroyFence(dev, f, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyBuffer(dev, a, NULL); vkDestroyBuffer(dev, v, NULL); vkDestroyBuffer(dev, b, NULL);
   vkFreeMemory(dev, ma, NULL); vkFreeMemory(dev, mv, NULL); vkFreeMemory(dev, mb, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   return mal != 0;
}
