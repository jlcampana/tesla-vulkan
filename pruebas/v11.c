/*
 * Vulkan 1.1 en cálculo.
 *
 *   ./v11 [prueba...]   sin argumentos, todas:
 *   base        vkCmdDispatchBase (base 2,1,0): gl_WorkGroupID y gl_GlobalInvocationID con la base
 *   subgrupo    subgrupos de 1 invocación (tamaño, invocación, elect, gl_SubgroupID, gl_NumSubgroups)
 *   plantilla   vkUpdateDescriptorSetWithTemplate (SSBO, UBO y array de 2 SSBO con paso propio)
 *   version     apiVersion 1.1 y propiedades de multiview y subgrupos
 *   int64       enteros de 64 bits (shaderInt64): aritmética, desplazamientos, comparaciones, división y
 *               conversiones, y findMSB/findLSB/bitCount/bitfieldReverse/bitfieldExtract de 32 bits, contra lo
 *               mismo calculado en la CPU
 *   v12         apiVersion 1.2: features de Vulkan12Features obligatorias, órdenes del núcleo de 1.2 y un shader
 *               en SPIR-V 1.5
 *   v13         apiVersion 1.3: features obligatorias (también bufferDeviceAddress y vulkanMemoryModel), propiedades,
 *               órdenes del núcleo, datos privados y vkGetPhysicalDeviceToolProperties
 *   m4          VK_KHR_maintenance4: feature y maxBufferSize, GetDevice{Buffer,Image}MemoryRequirements igual que con
 *               el objeto, LocalSizeId con una constante de especialización y el pipeline layout (y el de juego)
 *               destruidos justo después de crear el pipeline
 *   local       array privado de 2 KiB por hilo con índices dinámicos (memoria local mayor que la inicial)
 *   cero        VK_KHR_zero_initialize_workgroup_memory: memoria compartida con inicializador nulo tras otro shader
 *               que la deja sucia
 *   punto       VK_KHR_shader_integer_dot_product: empaquetados 4×8 con y sin signo, saturación y vectores de 32 bits
 *   inline      VK_EXT_inline_uniform_block: dos bloques y un UBO normal en el mismo conjunto; escritura directa en
 *               dos trozos, copia desde otro conjunto y plantilla
 *   bda         bufferDeviceAddress: lista enlazada repartida en dos buffers que el shader no tiene en descriptores,
 *               escritura y atómico a través de un puntero
 *   modelo      vulkanMemoryModel y DeviceScope: barrera de control con acquire/release, atomicStore/atomicLoad
 *               con semántica y barrera de memoria de dispositivo
 *   retro       EXT_pipeline_creation_cache_control y _feedback: FAIL_ON_PIPELINE_COMPILE_REQUIRED con caché vacía
 *               no crea; tras compilar en ella, sale de la caché (CACHE_HIT)
 *   push        VK_KHR_push_descriptor: escrituras y plantilla; el segundo push solo cambia dos bindings
 *   estadisticas  invocaciones de cálculo (pipelineStatisticsQuery, 1.0): dispatch directo e indirecto dentro
 *                 de la consulta y uno fuera; el command buffer se envía dos veces
 *   condicional   VK_EXT_conditional_rendering en cálculo: dispatch directo e indirecto con la condición falsa
 *                 (no escriben) y los dos con la verdadera; las invocaciones de cálculo solo cuentan los que pasan
 * SPDX-License-Identifier: MIT
 */
#define L 16
#include <time.h>
#include <unistd.h>
#include "comun.h"

#include "v11_base.spv.h"
#include "v11_subgrupo.spv.h"
#include "v11_plantilla.spv.h"
#include "v12_spirv.spv.h"
#include "v12_int64.spv.h"
#include "v13_tam.spv.h"
#include "v11_local.spv.h"
#include "v11_sucio.spv.h"
#include "v12_cero.spv.h"
#include "v12_punto.spv.h"
#include "v11_inline.spv.h"
#include "v12_bda.spv.h"
#include "v12_modelo.spv.h"

static bool
pedida(int argc, char **argv, const char *n)
{
   for (int i = 1; i < argc; i++)
      if (!strcmp(argv[i], n))
         return true;
   return false;
}

static int malos;
static char primero[160];
#define FALLO(...) do { if (!malos++) snprintf(primero, sizeof(primero), __VA_ARGS__); } while (0)

static int
resultado(const char *nombre)
{
   if (malos)
      printf("%-10s MAL: %d fallos; el primero %s\n", nombre, malos, primero);
   else
      printf("%-10s bien\n", nombre);
   int r = malos ? 1 : 0;
   malos = 0;
   return r;
}

static void
igual(const char *que, uint32_t v, uint32_t quiero)
{
   if (v != quiero)
      FALLO("%s = %08x, quería %08x", que, v, quiero);
}

/* Tubería de cálculo con un juego de «n» bindings de los tipos dados */
struct calc { VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline p; };

static struct calc
calc(const uint32_t *spv, size_t tam, uint32_t n, const VkDescriptorSetLayoutBinding *b)
{
   struct calc c;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = n, .pBindings = b },
        NULL, &c.dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &c.dsl },
        NULL, &c.pl));
   VkShaderModule m = modulo(spv, tam);
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = c.pl }, NULL, &c.p));
   vkDestroyShaderModule(dev, m, NULL);
   return c;
}

static void
calc_fin(struct calc *c)
{
   vkDestroyPipeline(dev, c->p, NULL);
   vkDestroyPipelineLayout(dev, c->pl, NULL);
   vkDestroyDescriptorSetLayout(dev, c->dsl, NULL);
}

static VkDescriptorPool dp;

static VkDescriptorSet
juego(const struct calc *c)
{
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &c->dsl }, &ds));
   return ds;
}

static void
escribir_ssbo(VkDescriptorSet ds, uint32_t binding, VkBuffer b)
{
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds, .dstBinding = binding, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ b, 0, VK_WHOLE_SIZE } }, 0, NULL);
}

static const VkDescriptorSetLayoutBinding un_ssbo = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
                                                      VK_SHADER_STAGE_COMPUTE_BIT, NULL };

static int
p_base(void)
{
   struct calc c = calc(v11_base, sizeof(v11_base), 1, &un_ssbo);
   struct buf o = buffer(64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *v = o.p;
   for (int i = 0; i < 64; i++)
      v[i] = 0xdeadbeef;
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatchBase(cb, 2, 1, 0, 2, 2, 1);
   terminar(cb);
   for (uint32_t y = 0; y < 4; y++)
      for (uint32_t x = 0; x < 16; x++) {
         const uint32_t wx = x / 4, wy = y;
         const bool dentro = wx >= 2 && wx < 4 && wy >= 1 && wy < 3;
         char que[32];
         snprintf(que, sizeof(que), "o[%u][%u]", y, x);
         igual(que, v[y * 16 + x], dentro ? (wx | wy << 8 | 0x1000000u) : 0xdeadbeef);
      }
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("base");
}

static int
p_subgrupo(void)
{
   struct calc c = calc(v11_subgrupo, sizeof(v11_subgrupo), 1, &un_ssbo);
   struct buf o = buffer(64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *v = o.p;
   memset(v, 0xcd, 64 * 4);
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   for (uint32_t i = 0; i < 16; i++) {
      char que[32];
      snprintf(que, sizeof(que), "básico[%u]", i);
      igual(que, v[i * 2], 1 | 0x10000u);
      snprintf(que, sizeof(que), "id[%u]", i);
      igual(que, v[i * 2 + 1], i | 16u << 8);
   }
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("subgrupo");
}

static int
p_plantilla(void)
{
   const VkDescriptorSetLayoutBinding b[3] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   struct calc c = calc(v11_plantilla, sizeof(v11_plantilla), 3, b);
   struct buf o = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf u = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   struct buf e0 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf e1 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *ov = o.p, *uv = u.p, *a = e0.p, *z = e1.p;
   memset(ov, 0xcd, 256);
   for (int i = 0; i < 4; i++)
      uv[i] = 0x100 + i;
   a[0] = 0xaaaa0000;
   z[0] = 0xbad;
   z[1] = 0xbbbb0001;

   /* datos de la aplicación: el array de SSBO va con un paso de 2 infos (el hueco no se lee) */
   struct {
      VkDescriptorBufferInfo o, u;
      VkDescriptorBufferInfo en[4];
   } datos = {
      .o = { o.b, 0, VK_WHOLE_SIZE }, .u = { u.b, 0, 16 },
      .en = { { e0.b, 0, VK_WHOLE_SIZE }, { 0 }, { e1.b, 0, VK_WHOLE_SIZE }, { 0 } },
   };
   const VkDescriptorUpdateTemplateEntry ent[3] = {
      { 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(__typeof__(datos), o), 0 },
      { 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, offsetof(__typeof__(datos), u), 0 },
      { 2, 0, 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, offsetof(__typeof__(datos), en),
        2 * sizeof(VkDescriptorBufferInfo) },
   };
   VkDescriptorUpdateTemplate t;
   MIRA(vkCreateDescriptorUpdateTemplate(dev, &(VkDescriptorUpdateTemplateCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, .descriptorUpdateEntryCount = 3,
        .pDescriptorUpdateEntries = ent, .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET,
        .descriptorSetLayout = c.dsl }, NULL, &t));
   VkDescriptorSet ds = juego(&c);
   vkUpdateDescriptorSetWithTemplate(dev, ds, t, &datos);

   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   for (int i = 0; i < 4; i++)
      igual("ubo", ov[i], 0x100 + i);
   igual("en[0]", ov[4], 0xaaaa0000);
   igual("en[1]", ov[5], 0xbbbb0001);
   vkDestroyDescriptorUpdateTemplate(dev, t, NULL);
   buffer_fin(&e1);
   buffer_fin(&e0);
   buffer_fin(&u);
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("plantilla");
}

static int
p_push(void)
{
   const VkDescriptorSetLayoutBinding b[3] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   struct calc c;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 3, .pBindings = b },
        NULL, &c.dsl));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &c.dsl },
        NULL, &c.pl));
   VkShaderModule m = modulo(v11_plantilla, sizeof(v11_plantilla));
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = c.pl }, NULL, &c.p));
   vkDestroyShaderModule(dev, m, NULL);
   PFN_vkCmdPushDescriptorSetKHR push =
      (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetKHR");
   PFN_vkCmdPushDescriptorSetWithTemplateKHR push_t = (PFN_vkCmdPushDescriptorSetWithTemplateKHR)
      vkGetDeviceProcAddr(dev, "vkCmdPushDescriptorSetWithTemplateKHR");
   if (!push || !push_t) {
      FALLO("sin vkCmdPushDescriptorSet");
      return resultado("push");
   }

   struct buf o1 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf o2 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf u1 = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   struct buf u2 = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   struct buf e0 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf e1 = buffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o1.p, 0xcd, 256);
   memset(o2.p, 0xcd, 256);
   for (int i = 0; i < 4; i++) {
      ((uint32_t *)u1.p)[i] = 0x100 + i;
      ((uint32_t *)u2.p)[i] = 0x200 + i;
   }
   ((uint32_t *)e0.p)[0] = 0xe0;
   ((uint32_t *)e1.p)[1] = 0xe1;

   VkDescriptorBufferInfo bi[4] = { { o1.b, 0, VK_WHOLE_SIZE }, { u1.b, 0, 16 },
                                    { e0.b, 0, VK_WHOLE_SIZE }, { e1.b, 0, VK_WHOLE_SIZE } };
   const VkWriteDescriptorSet w[3] = {
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0] },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &bi[1] },
      { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 2, .descriptorCount = 2,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[2] },
   };
   /* plantilla de push: solo la salida y el UBO */
   struct { VkDescriptorBufferInfo o, u; } datos = { { o2.b, 0, VK_WHOLE_SIZE }, { u2.b, 0, 16 } };
   const VkDescriptorUpdateTemplateEntry ent[2] = {
      { 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 0, 0 },
      { 1, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, sizeof(VkDescriptorBufferInfo), 0 },
   };
   VkDescriptorUpdateTemplate t;
   MIRA(vkCreateDescriptorUpdateTemplate(dev, &(VkDescriptorUpdateTemplateCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, .descriptorUpdateEntryCount = 2,
        .pDescriptorUpdateEntries = ent,
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_COMPUTE, .pipelineLayout = c.pl, .set = 0 }, NULL, &t));

   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   push(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 3, w);
   vkCmdDispatch(cb, 1, 1, 1);
   push_t(cb, t, c.pl, 0, &datos);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   const uint32_t *a = o1.p, *z = o2.p;
   for (int i = 0; i < 4; i++) {
      igual("o1 ubo", a[i], 0x100 + i);
      igual("o2 ubo", z[i], 0x200 + i);
   }
   igual("o1 en[0]", a[4], 0xe0);
   igual("o1 en[1]", a[5], 0xe1);
   igual("o2 en[0]", z[4], 0xe0);
   igual("o2 en[1]", z[5], 0xe1);
   vkDestroyDescriptorUpdateTemplate(dev, t, NULL);
   struct buf *bs[] = { &o1, &o2, &u1, &u2, &e0, &e1 };
   for (int i = 0; i < 6; i++)
      buffer_fin(bs[i]);
   calc_fin(&c);
   return resultado("push");
}

static int
p_estadisticas(void)
{
   struct calc c = calc(v11_base, sizeof(v11_base), 1, &un_ssbo);   /* local_size_x = 4 */
   struct buf o = buffer(1024 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf ind = buffer(12, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   struct buf cop = buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   ((uint32_t *)ind.p)[0] = 2, ((uint32_t *)ind.p)[1] = 3, ((uint32_t *)ind.p)[2] = 1;
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS, .queryCount = 1,
        .pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT }, NULL, &qp));
   VkCommandBuffer cb;
   MIRA(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 }, &cb));
   MIRA(vkBeginCommandBuffer(cb, &(VkCommandBufferBeginInfo){ .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO }));
   vkCmdResetQueryPool(cb, qp, 0, 1);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);                  /* fuera: no cuenta */
   vkCmdBeginQuery(cb, qp, 0, 0);
   vkCmdDispatch(cb, 3, 2, 2);                  /* 48 */
   vkCmdDispatchIndirect(cb, ind.b, 0);         /* 2·3·1·4 = 24 */
   vkCmdEndQuery(cb, qp, 0);
   vkCmdDispatch(cb, 2, 1, 1);                  /* fuera */
   vkCmdCopyQueryPoolResults(cb, qp, 0, 1, cop.b, 0, 16,
                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
   MIRA(vkEndCommandBuffer(cb));
   for (int vez = 0; vez < 2; vez++) {
      memset(cop.p, 0xcd, 16);
      MIRA(vkQueueSubmit(q, 1, &(VkSubmitInfo){ .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
           .commandBufferCount = 1, .pCommandBuffers = &cb }, VK_NULL_HANDLE));
      MIRA(vkQueueWaitIdle(q));
      uint64_t r[2] = { 0xcdcd, 0xcdcd };
      MIRA(vkGetQueryPoolResults(dev, qp, 0, 1, sizeof(r), r, sizeof(r),
                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      const uint64_t *cp = cop.p;
      if (r[0] != 72 || cp[0] != 72 || cp[1] != 1)
         FALLO("envío %d: GetQueryPoolResults %llu, copia %llu (lista %llu); quería 72", vez + 1,
               (unsigned long long)r[0], (unsigned long long)cp[0], (unsigned long long)cp[1]);
   }
   vkFreeCommandBuffers(dev, pool, 1, &cb);
   vkDestroyQueryPool(dev, qp, NULL);
   buffer_fin(&cop);
   buffer_fin(&ind);
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("estadisticas");
}

static int
p_condicional(void)
{
   PFN_vkCmdBeginConditionalRenderingEXT begin_cond = (PFN_vkCmdBeginConditionalRenderingEXT)
      vkGetDeviceProcAddr(dev, "vkCmdBeginConditionalRenderingEXT");
   PFN_vkCmdEndConditionalRenderingEXT end_cond = (PFN_vkCmdEndConditionalRenderingEXT)
      vkGetDeviceProcAddr(dev, "vkCmdEndConditionalRenderingEXT");
   if (!begin_cond || !end_cond) {
      FALLO("sin vkCmdBeginConditionalRenderingEXT");
      return resultado("condicional");
   }
   struct calc c = calc(v11_base, sizeof(v11_base), 1, &un_ssbo);   /* o[g.y·16 + g.x] = id del grupo | 1<<24 */
   struct buf o = buffer(64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   struct buf ind = buffer(12, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   struct buf cv = buffer(8, VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT);
   struct buf ind1 = buffer(12, VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   ((uint32_t *)ind1.p)[0] = 1, ((uint32_t *)ind1.p)[1] = 1, ((uint32_t *)ind1.p)[2] = 1;
   /* invocaciones de cálculo: solo las de los dispatch que pasan (16 + 4) */
   VkQueryPool qp;
   MIRA(vkCreateQueryPool(dev, &(VkQueryPoolCreateInfo){ .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS, .queryCount = 1,
        .pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT }, NULL, &qp));
   ((uint32_t *)ind.p)[0] = 4, ((uint32_t *)ind.p)[1] = 4, ((uint32_t *)ind.p)[2] = 1;
   ((uint32_t *)cv.p)[0] = 0, ((uint32_t *)cv.p)[1] = 1;
   for (int i = 0; i < 64; i++)
      ((uint32_t *)o.p)[i] = 0xdeadbeef;
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdResetQueryPool(cb, qp, 0, 1);
   vkCmdBeginQuery(cb, qp, 0, 0);
   /* falsa: todo el buffer (4×4 grupos de 4) por las dos vías */
   begin_cond(cb, &(VkConditionalRenderingBeginInfoEXT){
      .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = cv.b, .offset = 0 });
   vkCmdDispatch(cb, 4, 4, 1);
   vkCmdDispatchIndirect(cb, ind.b, 0);
   end_cond(cb);
   /* verdadera: solo la fila 0 */
   begin_cond(cb, &(VkConditionalRenderingBeginInfoEXT){
      .sType = VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, .buffer = cv.b, .offset = 4 });
   vkCmdDispatch(cb, 4, 1, 1);
   vkCmdDispatchIndirect(cb, ind1.b, 0);   /* el grupo (0,0) otra vez */
   end_cond(cb);
   vkCmdEndQuery(cb, qp, 0);
   terminar(cb);
   uint64_t inv = 0;
   MIRA(vkGetQueryPoolResults(dev, qp, 0, 1, 8, &inv, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
   igual("invocaciones", (uint32_t)inv, 20);
   vkDestroyQueryPool(dev, qp, NULL);
   buffer_fin(&ind1);
   const uint32_t *v = o.p;
   for (uint32_t y = 0; y < 4; y++)
      for (uint32_t x = 0; x < 16; x++) {
         char que[32];
         snprintf(que, sizeof(que), "o[%u][%u]", y, x);
         igual(que, v[y * 16 + x], y == 0 ? ((x / 4) | 0x1000000u) : 0xdeadbeef);
      }
   buffer_fin(&cv);
   buffer_fin(&ind);
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("condicional");
}

static int
p_version(void)
{
   VkPhysicalDeviceSubgroupProperties sg = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES };
   VkPhysicalDeviceMultiviewProperties mv = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES,
                                              .pNext = &sg };
   VkPhysicalDeviceProperties2 p = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &mv };
   vkGetPhysicalDeviceProperties2(pd, &p);
   igual("versión", VK_API_VERSION_MINOR(p.properties.apiVersion) >= 1, 1);
   igual("vistas >= 6", mv.maxMultiviewViewCount >= 6, 1);
   igual("subgrupo", sg.subgroupSize, 1);
   igual("etapas", !!(sg.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT), 1);
   VkPhysicalDeviceVulkan11Features f11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
   VkPhysicalDeviceFeatures2 f = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f11 };
   vkGetPhysicalDeviceFeatures2(pd, &f);
   igual("multiview", f11.multiview, 1);
   igual("drawParameters", f11.shaderDrawParameters, 1);
   return resultado("version");
}

static int
p_v12(void)
{
   VkPhysicalDeviceProperties p;
   vkGetPhysicalDeviceProperties(pd, &p);
   igual("versión 1.2", VK_API_VERSION_MINOR(p.apiVersion) >= 2, 1);
   VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
   VkPhysicalDeviceFeatures2 f = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12 };
   vkGetPhysicalDeviceFeatures2(pd, &f);
   igual("timelineSemaphore", f12.timelineSemaphore, 1);
   igual("imagelessFramebuffer", f12.imagelessFramebuffer, 1);
   igual("uniformBufferStandardLayout", f12.uniformBufferStandardLayout, 1);
   igual("shaderSubgroupExtendedTypes", f12.shaderSubgroupExtendedTypes, 1);
   igual("separateDepthStencilLayouts", f12.separateDepthStencilLayouts, 1);
   igual("hostQueryReset", f12.hostQueryReset, 1);
   igual("drawIndirectCount", f12.drawIndirectCount, 1);
   VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES };
   vkGetPhysicalDeviceProperties2(pd, &(VkPhysicalDeviceProperties2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p12 });
   igual("resolución SAMPLE_ZERO", !!(p12.supportedDepthResolveModes & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT), 1);
   static const char *const ordenes[] = {
      "vkCmdDrawIndirectCount", "vkCmdDrawIndexedIndirectCount", "vkCreateRenderPass2", "vkCmdBeginRenderPass2",
      "vkCmdNextSubpass2", "vkCmdEndRenderPass2", "vkResetQueryPool", "vkGetSemaphoreCounterValue",
      "vkWaitSemaphores", "vkSignalSemaphore", "vkGetBufferDeviceAddress", "vkGetBufferOpaqueCaptureAddress",
      "vkGetDeviceMemoryOpaqueCaptureAddress",
   };
   for (unsigned i = 0; i < sizeof(ordenes) / sizeof(ordenes[0]); i++)
      if (!vkGetDeviceProcAddr(dev, ordenes[i]))
         FALLO("sin %s", ordenes[i]);

   /* shader de SPIR-V 1.5 con constantes de empuje */
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &un_ssbo },
        NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_COMPUTE_BIT, 0, 4 } }, NULL, &pl));
   VkShaderModule m = modulo(v12_spirv, sizeof(v12_spirv));
   VkPipeline pp;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = pl }, NULL, &pp));
   vkDestroyShaderModule(dev, m, NULL);
   struct buf o = buffer(16 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *v = o.p;
   memset(v, 0xee, 16 * 4);
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pp);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 4, (uint32_t[]){ 3 });
   vkCmdDispatch(cb, 2, 1, 1);
   terminar(cb);
   for (uint32_t i = 0; i < 16; i++) {
      char que[16];
      snprintf(que, sizeof(que), "o[%u]", i);
      igual(que, v[i], i * 3 + 1);
   }
   buffer_fin(&o);
   vkDestroyPipeline(dev, pp, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   return resultado("v12");
}

/* Vulkan 1.3: versión, features obligatorias (las de 1.3 y las de 1.2 que pasan a serlo), propiedades, órdenes del
 * núcleo, datos privados y herramientas */
static int
p_v13(void)
{
   VkPhysicalDeviceProperties p;
   vkGetPhysicalDeviceProperties(pd, &p);
   igual("versión 1.3", VK_API_VERSION_MINOR(p.apiVersion) >= 3, 1);
   VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
   VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .pNext = &f13 };
   vkGetPhysicalDeviceFeatures2(pd, &(VkPhysicalDeviceFeatures2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12 });
#define F(s, n) igual(#n, s.n, 1)
   F(f13, robustImageAccess); F(f13, inlineUniformBlock); F(f13, pipelineCreationCacheControl);
   F(f13, privateData); F(f13, shaderDemoteToHelperInvocation); F(f13, shaderTerminateInvocation);
   F(f13, subgroupSizeControl); F(f13, computeFullSubgroups); F(f13, synchronization2);
   F(f13, shaderZeroInitializeWorkgroupMemory); F(f13, dynamicRendering); F(f13, shaderIntegerDotProduct);
   F(f13, maintenance4);
   F(f12, bufferDeviceAddress); F(f12, vulkanMemoryModel); F(f12, vulkanMemoryModelDeviceScope);
#undef F
   VkPhysicalDeviceVulkan13Properties p13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES };
   vkGetPhysicalDeviceProperties2(pd, &(VkPhysicalDeviceProperties2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p13 });
   igual("minSubgroupSize", p13.minSubgroupSize, 1);
   igual("maxSubgroupSize", p13.maxSubgroupSize, 1);
   igual("maxInlineUniformBlockSize >= 256", p13.maxInlineUniformBlockSize >= 256, 1);
   igual("maxInlineUniformTotalSize >= 256", p13.maxInlineUniformTotalSize >= 256, 1);
   igual("storageTexelBufferOffsetAlignmentBytes <= 256", p13.storageTexelBufferOffsetAlignmentBytes <= 256, 1);
   igual("maxBufferSize >= 1 GiB", p13.maxBufferSize >= (1ull << 30), 1);
   static const char *const ordenes[] = {
      "vkCmdBeginRendering", "vkCmdEndRendering", "vkCmdPipelineBarrier2", "vkQueueSubmit2", "vkCmdCopyBuffer2",
      "vkCmdBlitImage2", "vkCmdResolveImage2", "vkCmdSetEvent2", "vkCmdWriteTimestamp2", "vkCmdSetCullMode",
      "vkCmdSetPrimitiveRestartEnable", "vkCmdSetDepthBiasEnable", "vkCmdSetRasterizerDiscardEnable",
      "vkGetDeviceBufferMemoryRequirements", "vkGetDeviceImageMemoryRequirements", "vkCreatePrivateDataSlot",
      "vkSetPrivateData", "vkGetPrivateData", "vkDestroyPrivateDataSlot",
   };
   for (unsigned i = 0; i < sizeof(ordenes) / sizeof(ordenes[0]); i++)
      if (!vkGetDeviceProcAddr(dev, ordenes[i]))
         FALLO("sin %s", ordenes[i]);
   /* datos privados en el propio dispositivo y en un buffer */
   PFN_vkCreatePrivateDataSlot crear = (PFN_vkCreatePrivateDataSlot)vkGetDeviceProcAddr(dev, "vkCreatePrivateDataSlot");
   PFN_vkSetPrivateData poner = (PFN_vkSetPrivateData)vkGetDeviceProcAddr(dev, "vkSetPrivateData");
   PFN_vkGetPrivateData leer = (PFN_vkGetPrivateData)vkGetDeviceProcAddr(dev, "vkGetPrivateData");
   PFN_vkDestroyPrivateDataSlot borrar =
      (PFN_vkDestroyPrivateDataSlot)vkGetDeviceProcAddr(dev, "vkDestroyPrivateDataSlot");
   if (crear && poner && leer && borrar) {
      VkPrivateDataSlot slot;
      MIRA(crear(dev, &(VkPrivateDataSlotCreateInfo){ .sType = VK_STRUCTURE_TYPE_PRIVATE_DATA_SLOT_CREATE_INFO },
                 NULL, &slot));
      struct buf b = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      MIRA(poner(dev, VK_OBJECT_TYPE_DEVICE, (uint64_t)(uintptr_t)dev, slot, 42));
      MIRA(poner(dev, VK_OBJECT_TYPE_BUFFER, (uint64_t)b.b, slot, 0x123456789ull));
      uint64_t v1 = 0, v2 = 0;
      leer(dev, VK_OBJECT_TYPE_DEVICE, (uint64_t)(uintptr_t)dev, slot, &v1);
      leer(dev, VK_OBJECT_TYPE_BUFFER, (uint64_t)b.b, slot, &v2);
      igual("dato privado del dispositivo", (uint32_t)v1, 42);
      igual("dato privado del buffer", (uint32_t)(v2 >> 4), 0x12345678);
      buffer_fin(&b);
      borrar(dev, slot, NULL);
   }
   PFN_vkGetPhysicalDeviceToolProperties herr =
      (PFN_vkGetPhysicalDeviceToolProperties)vkGetInstanceProcAddr(inst, "vkGetPhysicalDeviceToolProperties");
   if (!herr) {
      FALLO("sin vkGetPhysicalDeviceToolProperties");
   } else {
      uint32_t n = 99;
      MIRA(herr(pd, &n, NULL));
   }
   return resultado("v13");
}

static int
p_m4(void)
{
   VkPhysicalDeviceMaintenance4Features f4 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES };
   vkGetPhysicalDeviceFeatures2(pd, &(VkPhysicalDeviceFeatures2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f4 });
   igual("maintenance4", f4.maintenance4, 1);
   VkPhysicalDeviceMaintenance4Properties p4 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES };
   vkGetPhysicalDeviceProperties2(pd, &(VkPhysicalDeviceProperties2){
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p4 });
   igual("maxBufferSize >= 2^30", p4.maxBufferSize >= (1u << 30), 1);

   PFN_vkGetDeviceBufferMemoryRequirementsKHR breq =
      (PFN_vkGetDeviceBufferMemoryRequirementsKHR)vkGetDeviceProcAddr(dev, "vkGetDeviceBufferMemoryRequirementsKHR");
   PFN_vkGetDeviceImageMemoryRequirementsKHR ireq =
      (PFN_vkGetDeviceImageMemoryRequirementsKHR)vkGetDeviceProcAddr(dev, "vkGetDeviceImageMemoryRequirementsKHR");
   if (!breq || !ireq)
      FALLO("sin vkGetDevice*MemoryRequirementsKHR");
   const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 1000,
                                    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT };
   const VkImageCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
                                   .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { 100, 37, 1 }, .mipLevels = 4,
                                   .arrayLayers = 3, .samples = VK_SAMPLE_COUNT_1_BIT,
                                   .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_SAMPLED_BIT };
   if (breq && ireq) {
      VkBuffer b;
      VkImage im;
      MIRA(vkCreateBuffer(dev, &bci, NULL, &b));
      MIRA(vkCreateImage(dev, &ici, NULL, &im));
      VkMemoryRequirements rb, ri;
      vkGetBufferMemoryRequirements(dev, b, &rb);
      vkGetImageMemoryRequirements(dev, im, &ri);
      VkMemoryRequirements2 db = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
      VkMemoryRequirements2 di = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
      breq(dev, &(VkDeviceBufferMemoryRequirements){ .sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS,
                                                    .pCreateInfo = &bci }, &db);
      ireq(dev, &(VkDeviceImageMemoryRequirements){ .sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS,
                                                   .pCreateInfo = &ici }, &di);
      igual("buffer: tamaño", db.memoryRequirements.size, rb.size);
      igual("buffer: alineación", db.memoryRequirements.alignment, rb.alignment);
      igual("buffer: tipos", db.memoryRequirements.memoryTypeBits, rb.memoryTypeBits);
      igual("imagen: tamaño", di.memoryRequirements.size, ri.size);
      igual("imagen: alineación", di.memoryRequirements.alignment, ri.alignment);
      igual("imagen: tipos", di.memoryRequirements.memoryTypeBits, ri.memoryTypeBits);
      vkDestroyImage(dev, im, NULL);
      vkDestroyBuffer(dev, b, NULL);
   }

   /* LocalSizeId: SPIR-V 1.6 de glslang con la versión bajada a 1.5 (OpExecutionModeId es de 1.2) */
   uint32_t spv[sizeof(v13_tam) / 4];
   memcpy(spv, v13_tam, sizeof(spv));
   spv[1] = 0x00010500;
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &un_ssbo },
        NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl },
        NULL, &pl));
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   VkShaderModule m = modulo(spv, sizeof(spv));
   VkPipeline pp;
   const uint32_t tam = 32;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main",
                   .pSpecializationInfo = &(VkSpecializationInfo){ 1, &(VkSpecializationMapEntry){ 0, 0, 4 }, 4,
                                                                   &tam } },
        .layout = pl }, NULL, &pp));
   vkDestroyShaderModule(dev, m, NULL);
   /* maintenance4: el pipeline no depende de que sigan vivos */
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   VkPipelineLayout pl2;   /* uno compatible para enlazar el juego */
   VkDescriptorSetLayout dsl2;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &un_ssbo },
        NULL, &dsl2));
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl2 },
        NULL, &pl2));
   struct buf o = buffer(64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   uint32_t *v = o.p;
   memset(v, 0xee, 64 * 4);
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pp);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl2, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 2, 1, 1);
   terminar(cb);
   for (uint32_t i = 0; i < 64; i += 5) {
      char que[16];
      snprintf(que, sizeof(que), "o[%u]", i);
      igual(que, v[i], 32000 + i);
   }
   buffer_fin(&o);
   vkDestroyPipeline(dev, pp, NULL);
   vkDestroyPipelineLayout(dev, pl2, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl2, NULL);
   return resultado("m4");
}

static int
p_local(void)
{
   struct calc c = calc(v11_local, sizeof(v11_local), 1, &un_ssbo);
   struct buf o = buffer(128 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 128 * 4);
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 2, 1, 1);
   terminar(cb);
   const uint32_t *v = o.p;
   for (uint32_t g = 0; g < 128; g += 3) {
      uint32_t a[512], s = 0;
      for (uint32_t i = 0; i < 512; i++)
         a[(i * 37u + g) & 511u] = i * g + 7u;
      for (uint32_t i = 0; i < 512; i++)
         s = s * 3u + a[(i * 101u + g * 5u) & 511u];
      char que[16];
      snprintf(que, sizeof(que), "o[%u]", g);
      igual(que, v[g], s);
   }
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("local");
}

/* VK_KHR_zero_initialize_workgroup_memory: un shader deja basura en la memoria compartida y otro, que la declara
 * con inicializador nulo, la tiene que leer a cero */
static int
p_cero(void)
{
   struct calc su = calc(v11_sucio, sizeof(v11_sucio), 1, &un_ssbo), ce = calc(v12_cero, sizeof(v12_cero), 1, &un_ssbo);
   struct buf b = buffer(2 * 64 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), o = buffer(2 * 256 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 2 * 256 * 4);
   VkDescriptorSet d1 = juego(&su), d2 = juego(&ce);
   escribir_ssbo(d1, 0, b.b);
   escribir_ssbo(d2, 0, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, su.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, su.pl, 0, 1, &d1, 0, NULL);
   vkCmdDispatch(cb, 2, 1, 1);
   vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL,
                        0, NULL, 0, NULL);
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ce.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, ce.pl, 0, 1, &d2, 0, NULL);
   vkCmdDispatch(cb, 2, 1, 1);
   terminar(cb);
   igual("basura[0]", ((uint32_t *)b.p)[0], 0xdeadbeefu + 1);
   const uint32_t *v = o.p;
   int malos = 0;
   for (int i = 0; i < 512; i++)
      if (v[i] && !malos++)
         igual("o[primero distinto de 0]", v[i], 0);
   buffer_fin(&b);
   buffer_fin(&o);
   calc_fin(&su);
   calc_fin(&ce);
   return resultado("cero");
}

static int64_t
punto8(uint32_t a, uint32_t b, bool con_signo)
{
   int64_t r = 0;
   for (int i = 0; i < 4; i++) {
      int64_t x = (a >> (8 * i)) & 0xff, y = (b >> (8 * i)) & 0xff;
      if (con_signo) {
         x = (int8_t)x;
         y = (int8_t)y;
      }
      r += x * y;
   }
   return r;
}

/* VK_KHR_shader_integer_dot_product (nir lo baja a multiplicaciones y sumas) */
static int
p_punto(void)
{
   struct calc c = calc(v12_punto, sizeof(v12_punto), 1, &un_ssbo);
   struct buf b = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   const uint32_t e[8] = { 0x01ff7f80, 0x80fe0302, 0x7f7f7f7f, 0x7f7f7f7f, 0x7fffffff, 0xffffff00, 100, 0 };
   memcpy(b.p, e, sizeof(e));
   memset((char *)b.p + 32, 0xee, 32);
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, b.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   const uint32_t *o = (uint32_t *)b.p + 8;
   int64_t s2 = punto8(e[2], e[3], true) + (int32_t)e[4];
   int64_t u3 = punto8(e[2], e[3], false) + e[5];
   int64_t s5 = (int64_t)e[6] * e[6] + 1 + 0x7fffff00;
   igual("o[0] (4×8 sin signo)", o[0], (uint32_t)punto8(e[0], e[1], false));
   igual("o[1] (4×8 con signo)", o[1], (uint32_t)punto8(e[0], e[1], true));
   igual("o[2] (con signo, saturado)", o[2], (uint32_t)(s2 > INT32_MAX ? INT32_MAX : s2));
   igual("o[3] (sin signo, saturado)", o[3], (uint32_t)(u3 > UINT32_MAX ? UINT32_MAX : u3));
   igual("o[4] (ivec3)", o[4], (uint32_t)(-(int32_t)e[0] + 2 * (int32_t)e[1] - 3 * (int32_t)e[2]));
   igual("o[5] (ivec2 saturado)", o[5], (uint32_t)(s5 > INT32_MAX ? INT32_MAX : s5));
   buffer_fin(&b);
   calc_fin(&c);
   return resultado("punto");
}

/* EXT_pipeline_creation_cache_control y creation_feedback: con una caché vacía y FAIL_ON_PIPELINE_COMPILE_REQUIRED
 * no se crea; compilado una vez en ella, la segunda vez sale de la caché */
static VkResult
crear_con(VkPipelineCache pc, VkPipelineLayout pl, VkShaderModule m, VkPipelineCreateFlags f,
          VkPipelineCreationFeedback *fb, VkPipeline *p)
{
   VkPipelineCreationFeedback etapa;
   *p = VK_NULL_HANDLE;
   return vkCreateComputePipelines(dev, pc, 1, &(VkComputePipelineCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .flags = f,
      .pNext = &(VkPipelineCreationFeedbackCreateInfo){
         .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO, .pPipelineCreationFeedback = fb,
         .pipelineStageCreationFeedbackCount = 1, .pPipelineStageCreationFeedbacks = &etapa },
      .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                 .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
      .layout = pl }, NULL, p);
}

static int
p_retro(void)
{
   struct calc c = calc(v12_punto, sizeof(v12_punto), 1, &un_ssbo);
   /* la constante 0xdeadbeef cambiada por una al azar: un shader que no está en la caché de disco */
   uint32_t spv[sizeof(v11_sucio) / 4];
   memcpy(spv, v11_sucio, sizeof(spv));
   int cambiadas = 0;
   srand(time(NULL) ^ getpid());
   for (size_t i = 5; i < sizeof(spv) / 4; i++)
      if (spv[i] == 0xdeadbeefu) {
         spv[i] = 0x10000000u | ((uint32_t)rand() & 0x0fffffffu);
         cambiadas++;
      }
   if (cambiadas != 1)
      FALLO("%d constantes 0xdeadbeef en el SPIR-V (quería 1)", cambiadas);
   VkShaderModule m = modulo(spv, sizeof(spv));
   VkPipelineCache pc;
   MIRA(vkCreatePipelineCache(dev, &(VkPipelineCacheCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO }, NULL, &pc));
   const VkPipelineCreateFlags fallar = VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
   VkPipelineCreationFeedback fb = { 0 };
   VkPipeline p;
   VkResult r = crear_con(pc, c.pl, m, fallar, &fb, &p);
   if (r != VK_PIPELINE_COMPILE_REQUIRED || p)
      FALLO("caché vacía: %d (quería VK_PIPELINE_COMPILE_REQUIRED y sin pipeline)", r);
   vkDestroyPipeline(dev, p, NULL);
   fb = (VkPipelineCreationFeedback){ 0 };
   MIRA(crear_con(pc, c.pl, m, 0, &fb, &p));
   if (!(fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT))
      FALLO("primera creación: feedback %x sin VALID", fb.flags);
   vkDestroyPipeline(dev, p, NULL);
   fb = (VkPipelineCreationFeedback){ 0 };
   r = crear_con(pc, c.pl, m, fallar, &fb, &p);
   if (r != VK_SUCCESS || !p)
      FALLO("segunda creación: %d", r);
   if (!(fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT))
      FALLO("segunda creación: feedback %x sin CACHE_HIT", fb.flags);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyPipelineCache(dev, pc, NULL);
   vkDestroyShaderModule(dev, m, NULL);
   calc_fin(&c);
   return resultado("retro");
}

/* VK_EXT_inline_uniform_block: escritura directa (en dos trozos), copia desde otro conjunto y plantilla */
static void
escribir_inline(VkDescriptorSet ds, uint32_t binding, uint32_t off, const void *datos, uint32_t n)
{
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = &(VkWriteDescriptorSetInlineUniformBlock){
           .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_INLINE_UNIFORM_BLOCK, .dataSize = n, .pData = datos },
        .dstSet = ds, .dstBinding = binding, .dstArrayElement = off, .descriptorCount = n,
        .descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK }, 0, NULL);
}

static int
p_inline(void)
{
   const VkDescriptorSetLayoutBinding b[4] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 32, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 2, VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 8, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   struct calc c = calc(v11_inline, sizeof(v11_inline), 4, b);
   VkDescriptorPool pool;
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = &(VkDescriptorPoolInlineUniformBlockCreateInfo){
           .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO,
           .maxInlineUniformBlockBindings = 4 },
        .maxSets = 2, .poolSizeCount = 3,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 },
                                                { VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, 80 } } }, NULL, &pool));
   VkDescriptorSet ds[2];
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
        .descriptorSetCount = 2, .pSetLayouts = (VkDescriptorSetLayout[]){ c.dsl, c.dsl } }, ds));
   struct buf o = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), u = buffer(256, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   memset(o.p, 0xee, 64);
   *(uint32_t *)u.p = 0x55555555;
   escribir_ssbo(ds[0], 0, o.b);
   vkUpdateDescriptorSets(dev, 1, &(VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = ds[0], .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
        .pBufferInfo = &(VkDescriptorBufferInfo){ u.b, 0, VK_WHOLE_SIZE } }, 0, NULL);
   const uint32_t a0[4] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444 };
   const uint32_t a1[4] = { 0x5, 0x6, 0x7, 0x88888888 };
   escribir_inline(ds[0], 1, 16, a1, 16);
   escribir_inline(ds[0], 1, 0, a0, 16);
   /* b en el otro conjunto y copiado */
   const uint32_t bb[2] = { 0x99999999, 0xaaaaaaaa };
   escribir_inline(ds[1], 2, 0, bb, 8);
   vkUpdateDescriptorSets(dev, 0, NULL, 1, &(VkCopyDescriptorSet){ .sType = VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET,
        .srcSet = ds[1], .srcBinding = 2, .dstSet = ds[0], .dstBinding = 2, .descriptorCount = 8 });
   /* a[0].y con una plantilla */
   VkDescriptorUpdateTemplate t;
   MIRA(vkCreateDescriptorUpdateTemplate(dev, &(VkDescriptorUpdateTemplateCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO, .descriptorUpdateEntryCount = 1,
        .pDescriptorUpdateEntries = &(VkDescriptorUpdateTemplateEntry){ .dstBinding = 1, .dstArrayElement = 4,
           .descriptorCount = 4, .descriptorType = VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK, .offset = 8 },
        .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_DESCRIPTOR_SET, .descriptorSetLayout = c.dsl }, NULL, &t));
   const uint32_t datos_p[3] = { 0, 0, 0xbbbbbbbb };
   vkUpdateDescriptorSetWithTemplate(dev, ds[0], t, datos_p);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds[0], 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   const uint32_t *v = o.p;
   igual("a[0].x", v[0], 0x11111111);
   igual("a[0].y (plantilla)", v[1], 0xbbbbbbbb);
   igual("a[1].w", v[2], 0x88888888);
   igual("b0 (copia)", v[3], 0x99999999);
   igual("b1 (copia)", v[4], 0xaaaaaaaa);
   igual("u (UBO normal)", v[5], 0x55555555);
   vkDestroyDescriptorUpdateTemplate(dev, t, NULL);
   vkDestroyDescriptorPool(dev, pool, NULL);
   buffer_fin(&o);
   buffer_fin(&u);
   calc_fin(&c);
   return resultado("inline");
}

/* Buffer con dirección (SHADER_DEVICE_ADDRESS y memoria con DEVICE_ADDRESS), mapeado */
struct buf_dir { VkBuffer b; VkDeviceMemory m; void *p; VkDeviceAddress dir; };

static struct buf_dir
buffer_dir(VkDeviceSize tam)
{
   struct buf_dir r;
   MIRA(vkCreateBuffer(dev, &(VkBufferCreateInfo){ .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = tam,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT }, NULL, &r.b));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(dev, r.b, &req);
   MIRA(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &(VkMemoryAllocateFlagsInfo){ .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
                                               .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT },
        .allocationSize = req.size,
        .memoryTypeIndex = tipo_memoria(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) }, NULL, &r.m));
   MIRA(vkBindBufferMemory(dev, r.b, r.m, 0));
   MIRA(vkMapMemory(dev, r.m, 0, VK_WHOLE_SIZE, 0, &r.p));
   r.dir = vkGetBufferDeviceAddress(dev, &(VkBufferDeviceAddressInfo){
      .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = r.b });
   return r;
}

static void
buffer_dir_fin(struct buf_dir *b)
{
   vkDestroyBuffer(dev, b->b, NULL);
   vkFreeMemory(dev, b->m, NULL);
}

/* bufferDeviceAddress: lista enlazada repartida en dos buffers (que el shader no tiene en descriptores), escritura
 * y atómico por puntero */
static int
p_bda(void)
{
   const VkDescriptorSetLayoutBinding b = { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
   VkDescriptorSetLayout dsl;
   MIRA(vkCreateDescriptorSetLayout(dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &b },
        NULL, &dsl));
   VkPipelineLayout pl;
   MIRA(vkCreatePipelineLayout(dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){ VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 } }, NULL, &pl));
   VkShaderModule m = modulo(v12_bda, sizeof(v12_bda));
   VkPipeline p;
   MIRA(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = m, .pName = "main" },
        .layout = pl }, NULL, &p));
   vkDestroyShaderModule(dev, m, NULL);
   struct buf_dir x = buffer_dir(4096), y = buffer_dir(4096), d = buffer_dir(256);
   /* nodos de 16 bytes: v, relleno, sig. Orden: x[0] → y[2] → x[5] → y[1] */
   struct nodo { uint32_t v, pad; uint64_t sig; };
   struct nodo *nx = x.p, *ny = y.p;
   nx[0] = (struct nodo){ 3, 0, y.dir + 2 * 16 };
   ny[2] = (struct nodo){ 1, 0, x.dir + 5 * 16 };
   nx[5] = (struct nodo){ 4, 0, y.dir + 1 * 16 };
   ny[1] = (struct nodo){ 1, 0, 0 };
   uint32_t *dd = d.p;
   memset(dd, 0, 256);
   dd[4] = 100;
   dd[5] = 0x5555;
   struct buf o = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 64);
   VkDescriptorSet ds;
   MIRA(vkAllocateDescriptorSets(dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl }, &ds));
   escribir_ssbo(ds, 0, o.b);
   const uint64_t pc[2] = { x.dir, d.dir };
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
   vkCmdPushConstants(cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 16, pc);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   const uint32_t *v = o.p;
   igual("lista", v[0], 3141);
   igual("dirección alta", v[1], (uint32_t)(x.dir >> 32));
   igual("atómico (anterior)", v[2], 100);
   igual("lectura", v[3], 0x5555);
   igual("escrito por puntero", dd[3], 0x1234);
   igual("atómico", dd[4], 105);
   vkDestroyPipeline(dev, p, NULL);
   vkDestroyPipelineLayout(dev, pl, NULL);
   vkDestroyDescriptorSetLayout(dev, dsl, NULL);
   buffer_dir_fin(&x);
   buffer_dir_fin(&y);
   buffer_dir_fin(&d);
   buffer_fin(&o);
   return resultado("bda");
}

/* vulkanMemoryModel: barreras con semántica, atomicStore/atomicLoad (release/acquire) en ámbito dispositivo */
static int
p_modelo(void)
{
   const VkDescriptorSetLayoutBinding b[2] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   struct calc c = calc(v12_modelo, sizeof(v12_modelo), 2, b);
   struct buf o = buffer(128 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), d = buffer(128 * 4, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   memset(o.p, 0xee, 128 * 4);
   memset(d.p, 0, 128 * 4);
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, o.b);
   escribir_ssbo(ds, 1, d.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 2, 1, 1);
   terminar(cb);
   const uint32_t *v = o.p;
   for (uint32_t g = 0; g < 128; g++) {
      uint32_t i = g % 64, vec = (i + 1) & 63, base = g - i;
      char que[16];
      snprintf(que, sizeof(que), "o[%u]", g);
      igual(que, v[g], vec * 3 + 1 + 1000 * (base + vec + 7));
   }
   buffer_fin(&o);
   buffer_fin(&d);
   calc_fin(&c);
   return resultado("modelo");
}

static int
p_int64(void)
{
   const VkDescriptorSetLayoutBinding b[2] = {
      { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
      { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
   };
   struct calc c = calc(v12_int64, sizeof(v12_int64), 2, b);
   struct buf e = buffer(64, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT), o = buffer(64 * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   const uint64_t a[4] = { 0x123456789abcdef0ull, 0xfedcba9876543210ull, 0x00000001ffffffffull, 7 };
   /* (no 0x80000000: int(z)·−3 pasa por −INT_MIN, que nv50 satura; ver CLAUDE.md) */
   const int64_t sv[4] = { -0x123456789ll, 0x7fffffffffffll, -1, 0x80000001ll };
   memcpy(e.p, a, sizeof(a));
   memcpy((char *)e.p + 32, sv, sizeof(sv));
   memset(o.p, 0xee, 64 * 8);
   VkDescriptorSet ds = juego(&c);
   escribir_ssbo(ds, 0, e.b);
   escribir_ssbo(ds, 1, o.b);
   VkCommandBuffer cb = empezar();
   vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.p);
   vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c.pl, 0, 1, &ds, 0, NULL);
   vkCmdDispatch(cb, 1, 1, 1);
   terminar(cb);
   const uint64_t *v = o.p;
   for (uint32_t i = 0; i < 4; i++) {
      const uint64_t x = a[i], y = a[(i + 1) % 4];
      const int64_t z = sv[i];
      const uint32_t u = x >> 32, w = (uint32_t)x;
      const int32_t zi = (int32_t)z;
      uint32_t rev = 0;
      for (int k = 0; k < 32; k++)
         rev |= ((u >> k) & 1u) << (31 - k);
      const uint32_t msb_z = zi < 0 ? (~zi ? 32 - __builtin_clz(~zi) : 0) : (zi ? 32 - __builtin_clz(zi) : 0);
      const uint64_t q[16] = {
         x + y, x - y, x * y, x << (i * 13 + 3), x >> (i * 11 + 5), (uint64_t)(z >> 7),
         (x > y ? 1u : 0u) | (z < 0 ? 2u : 0u) | (x == y ? 4u : 0u),
         y ? x / y : 0, y ? x % y : 0, (uint64_t)(uint32_t)x | ((uint64_t)i << 40),
         (uint64_t)((int64_t)(int32_t)z * -3), (x & y) ^ (x | ~y),
         (uint64_t)(u ? 32 - __builtin_clz(u) : 0) | ((uint64_t)(w ? __builtin_ctz(w) + 1 : 0) << 32),
         (uint64_t)msb_z | ((uint64_t)__builtin_popcount(w) << 32),
         (uint64_t)rev | ((uint64_t)((w >> (i * 5)) & 0x1ff) << 32),
         (uint64_t)(63 - __builtin_clzll(x)),
      };
      for (uint32_t k = 0; k < 16; k++)
         if (v[i * 16 + k] != q[k])
            FALLO("o[%u][%u] = %016llx, quería %016llx", i, k, (unsigned long long)v[i * 16 + k],
                  (unsigned long long)q[k]);
   }
   buffer_fin(&e);
   buffer_fin(&o);
   calc_fin(&c);
   return resultado("int64");
}

int
main(int argc, char **argv)
{
   api_version = VK_API_VERSION_1_3;
   static const char *const ext[] = { "VK_KHR_push_descriptor", "VK_EXT_conditional_rendering",
                                      "VK_KHR_maintenance4", "VK_KHR_zero_initialize_workgroup_memory", "VK_KHR_shader_integer_dot_product",
                                      "VK_EXT_pipeline_creation_feedback", "VK_EXT_pipeline_creation_cache_control",
                                      "VK_EXT_inline_uniform_block", "VK_KHR_buffer_device_address",
                                      "VK_KHR_vulkan_memory_model", "VK_EXT_private_data" };
   ext_dispositivo = ext;
   n_ext_dispositivo = 11;
   static const VkPhysicalDevicePrivateDataFeaturesEXT f_pd = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES_EXT, .privateData = VK_TRUE };
   static const VkPhysicalDeviceVulkanMemoryModelFeaturesKHR f_mm = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES_KHR, .pNext = (void *)&f_pd,
      .vulkanMemoryModel = VK_TRUE,
      .vulkanMemoryModelDeviceScope = VK_TRUE };
   static const VkPhysicalDeviceBufferDeviceAddressFeaturesKHR f_bda = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR, .pNext = (void *)&f_mm,
      .bufferDeviceAddress = VK_TRUE };
   static const VkPhysicalDeviceInlineUniformBlockFeaturesEXT f_iu = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES_EXT, .pNext = (void *)&f_bda,
      .inlineUniformBlock = VK_TRUE };
   static const VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT f_cc = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT, .pNext = (void *)&f_iu,
      .pipelineCreationCacheControl = VK_TRUE };
   static const VkPhysicalDeviceShaderIntegerDotProductFeaturesKHR f_dp = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES_KHR, .pNext = (void *)&f_cc,
      .shaderIntegerDotProduct = VK_TRUE };
   static const VkPhysicalDeviceZeroInitializeWorkgroupMemoryFeaturesKHR f_zi = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ZERO_INITIALIZE_WORKGROUP_MEMORY_FEATURES_KHR, .pNext = (void *)&f_dp,
      .shaderZeroInitializeWorkgroupMemory = VK_TRUE };
   static const VkPhysicalDeviceMaintenance4Features f_m4 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_4_FEATURES, .pNext = (void *)&f_zi,
      .maintenance4 = VK_TRUE };
   static const VkPhysicalDeviceConditionalRenderingFeaturesEXT f_cr = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CONDITIONAL_RENDERING_FEATURES_EXT, .pNext = (void *)&f_m4,
      .conditionalRendering = VK_TRUE };
   pnext_dispositivo = &f_cr;
   iniciar(&(VkPhysicalDeviceFeatures){ .pipelineStatisticsQuery = VK_TRUE, .shaderInt64 = VK_TRUE });
   MIRA(vkCreateDescriptorPool(dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 16, .poolSizeCount = 2,
        .pPoolSizes = (VkDescriptorPoolSize[]){ { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32 },
                                                { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 8 } } }, NULL, &dp));
#define SI(n) (argc < 2 || pedida(argc, argv, n))
   int fallos = 0;
   if (SI("version")) fallos += p_version();
   if (SI("v12")) fallos += p_v12();
   if (SI("v13")) fallos += p_v13();
   if (SI("int64")) fallos += p_int64();
   if (SI("m4")) fallos += p_m4();
   if (SI("local")) fallos += p_local();
   if (SI("cero")) fallos += p_cero();
   if (SI("punto")) fallos += p_punto();
   if (SI("retro")) fallos += p_retro();
   if (SI("inline")) fallos += p_inline();
   if (SI("bda")) fallos += p_bda();
   if (SI("modelo")) fallos += p_modelo();
   if (SI("base")) fallos += p_base();
   if (SI("subgrupo")) fallos += p_subgrupo();
   if (SI("plantilla")) fallos += p_plantilla();
   if (SI("push")) fallos += p_push();
   if (SI("estadisticas")) fallos += p_estadisticas();
   if (SI("condicional")) fallos += p_condicional();
   printf(fallos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", fallos);
   vkDestroyDescriptorPool(dev, dp, NULL);
   acabar();
   return fallos ? 1 : 0;
}
