/* Prueba de la fase 1 del driver «tesla»: dispositivo, memoria de cada tipo (reservar, mapear, escribir,
 * leer), buffers y vallas. No manda trabajo a la gráfica.
 * Uso: VK_DRIVER_FILES=~/vk/tesla/tesla_icd.json ./memoria */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define MIRA(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "FALLO %s = %d (línea %d)\n", #x, r_, __LINE__); exit(1); } } while (0)

int main(void) {
   VkInstance inst;
   VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0 };
   MIRA(vkCreateInstance(&(VkInstanceCreateInfo){ .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app }, NULL, &inst));

   uint32_t n = 1; VkPhysicalDevice pd;
   VkResult r = vkEnumeratePhysicalDevices(inst, &n, &pd);
   if (n == 0 || (r != VK_SUCCESS && r != VK_INCOMPLETE)) { fprintf(stderr, "sin dispositivos\n"); return 1; }
   VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(pd, &props);
   printf("dispositivo: %s\n", props.deviceName);

   float prio = 1.0f;
   VkDevice dev;
   MIRA(vkCreateDevice(pd, &(VkDeviceCreateInfo){ .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio } },
        NULL, &dev));
   VkQueue q; vkGetDeviceQueue(dev, 0, 0, &q);

   VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
   int fallos = 0;
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++) {
      VkMemoryPropertyFlags f = mp.memoryTypes[t].propertyFlags;
      const VkDeviceSize tam = 4 << 20;
      VkDeviceMemory mem;
      MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
           .allocationSize = tam, .memoryTypeIndex = t }, NULL, &mem));
      printf("tipo %u (montón %u, flags 0x%x): reservados 4 MiB", t, mp.memoryTypes[t].heapIndex, f);
      if (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
         uint32_t *p;
         MIRA(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p));
         for (uint32_t i = 0; i < tam / 4; i++) p[i] = i * 2654435761u;
         uint32_t mal = 0;
         for (uint32_t i = 0; i < tam / 4; i++) if (p[i] != i * 2654435761u) mal++;
         vkUnmapMemory(dev, mem);
         MIRA(vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&p));
         for (uint32_t i = 0; i < tam / 4; i++) if (p[i] != i * 2654435761u) mal++;
         vkUnmapMemory(dev, mem);
         printf(", escrito y releído (también tras volver a mapear): %s", mal ? "MAL" : "bien");
         if (mal) fallos++;
      }
      VkBuffer b;
      MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
           .size = 65536, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT }, NULL, &b));
      VkMemoryRequirements req; vkGetBufferMemoryRequirements(dev, b, &req);
      MIRA(vkBindBufferMemory(dev, b, mem, 65536));
      printf(", buffer de 64 KiB (alin. %llu, tipos 0x%x) enlazado\n",
             (unsigned long long)req.alignment, req.memoryTypeBits);
      vkDestroyBuffer(dev, b, NULL);
      vkFreeMemory(dev, mem, NULL);
   }

   /* Valla: un envío vacío la tiene que señalar */
   VkFence fence;
   MIRA(vkCreateFence(dev, &(VkFenceCreateInfo){ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }, NULL, &fence));
   MIRA(vkQueueSubmit(q, 0, NULL, fence));
   MIRA(vkWaitForFences(dev, 1, &fence, VK_TRUE, 1000000000ull));
   printf("valla de un envío vacío: señalada\n");
   vkDestroyFence(dev, fence, NULL);
   MIRA(vkDeviceWaitIdle(dev));

   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(inst, NULL);
   printf(fallos ? "RESULTADO: FALLOS\n" : "RESULTADO: todo bien\n");
   return fallos != 0;
}
