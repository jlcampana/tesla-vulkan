/*
 * Dispositivo físico: detecta la gráfica Tesla y describe lo que puede hacer.
 * Límites tomados del driver OpenGL nv50 de Mesa (nv50_screen.c) y de los mínimos de Vulkan 1.0.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include "util/u_atomic.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <xf86drm.h>

#include "drm-uapi/nouveau_drm.h"
#include "git_sha1.h"
#include "util/disk_cache.h"
#include "util/os_misc.h"
#include "util/u_debug.h"
#include "vk_drm_syncobj.h"
#include "vk_util.h"
#include "vulkan/wsi/wsi_common.h"

/* Chipsets con la clase 3D NVA3_3D (la más moderna de Tesla): GT215, GT216, GT218 y MCP89 */
static bool
tvk_chipset_supported(uint32_t chipset)
{
   switch (chipset) {
   case 0xa3: case 0xa5: case 0xa8: case 0xaf:
      return true;
   default:
      return debug_get_bool_option("TVK_ANY_TESLA", false) &&
             (chipset == 0x50 || (chipset >= 0x84 && chipset <= 0xaf));
   }
}

static const char *
tvk_chipset_name(uint32_t chipset)
{
   switch (chipset) {
   case 0xa3: return "GT215";
   case 0xa5: return "GT216";
   case 0xa8: return "GT218";
   case 0xaf: return "MCP89";
   default:   return "Tesla";
   }
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
tvk_wsi_proc_addr(VkPhysicalDevice physicalDevice, const char *pName)
{
   VK_FROM_HANDLE(tvk_physical_device, pdev, physicalDevice);
   return vk_instance_get_proc_addr_unchecked(pdev->vk.instance, pName);
}

static void
tvk_get_device_extensions(struct vk_device_extension_table *ext)
{
   *ext = (struct vk_device_extension_table) {
      .KHR_dedicated_allocation = true,
      .KHR_get_memory_requirements2 = true,
      .KHR_bind_memory2 = true,
      .KHR_maintenance1 = true,
      .KHR_draw_indirect_count = true,    /* triangulo: ind_cuenta, ind_cuenta_idx */
      .KHR_external_memory = true,
      .KHR_external_memory_fd = true,
      .EXT_external_memory_dma_buf = true,
      .EXT_transform_feedback = true,     /* xfb */
      /* Vulkan 1.1 */
      .KHR_16bit_storage = true,          /* sin las features: solo la extensión */
      .KHR_descriptor_update_template = true, /* calculo: plantilla */
      .KHR_device_group = true,           /* calculo: base (vkCmdDispatchBase) */
      .KHR_external_fence = true,
      .KHR_external_semaphore = true,
      .KHR_maintenance2 = true,
      .KHR_maintenance3 = true,
      .KHR_maintenance4 = true,
      .KHR_multiview = true,
      .KHR_relaxed_block_layout = true,
      .KHR_sampler_mirror_clamp_to_edge = true, /* estado: espejo */
      .KHR_shader_draw_parameters = true,
      .KHR_storage_buffer_storage_class = true,
      .KHR_variable_pointers = true,      /* sin las features: solo la extensión */
      /* sueltas, de 1.2 y 1.3 (pruebas/extensiones.c) */
      .KHR_create_renderpass2 = true,
      .KHR_push_descriptor = true,        /* v11: push */
      .KHR_vertex_attribute_divisor = true, /* extensiones: divisor */
      .EXT_vertex_attribute_divisor = true,
      .KHR_depth_stencil_resolve = true,  /* extensiones: resolver_z (solo la muestra 0) */
      .KHR_driver_properties = true,
      .KHR_dynamic_rendering = true,
      .KHR_image_format_list = true,
      .KHR_imageless_framebuffer = true,
      .KHR_index_type_uint8 = true,
      .EXT_index_type_uint8 = true,
      .EXT_4444_formats = true,
      .EXT_custom_border_color = true,
      .EXT_depth_clip_enable = true,
      .EXT_provoking_vertex = true,
      .KHR_line_rasterization = true,
      .EXT_memory_budget = true,
      .EXT_shader_demote_to_helper_invocation = true,
      .EXT_vertex_input_dynamic_state = true,
      .KHR_copy_commands2 = true,
      .KHR_synchronization2 = true,
      .KHR_load_store_op_none = true,
      .EXT_load_store_op_none = true,
      .KHR_shader_terminate_invocation = true,
      .EXT_primitive_topology_list_restart = true,
      .KHR_zero_initialize_workgroup_memory = true,
      .KHR_shader_expect_assume = true,
      .EXT_color_write_enable = true,
      .KHR_shader_integer_dot_product = true,
      .EXT_pipeline_creation_feedback = true,
      .EXT_pipeline_creation_cache_control = true,
      .EXT_inline_uniform_block = true,
      .EXT_image_robustness = true,
      .KHR_buffer_device_address = true,
      .KHR_vulkan_memory_model = true,
      .EXT_private_data = true,
      .EXT_tooling_info = true,
      .EXT_texel_buffer_alignment = true,
      .EXT_subgroup_size_control = true,
      .EXT_robustness2 = true,
      .EXT_pci_bus_info = true,
      .EXT_map_memory_placed = true,
      .KHR_map_memory2 = true,
      .EXT_line_rasterization = true,
      .KHR_separate_depth_stencil_layouts = true,
      .KHR_shader_non_semantic_info = true,
      /* de 1.2 que solo declaran (el compilador ya acepta SPIR-V 1.4+ y sus modos; subgrupos de 1 invocación) */
      .KHR_shader_float_controls = true,
      .KHR_spirv_1_4 = true,
      .KHR_shader_subgroup_extended_types = true,
      .EXT_separate_stencil_usage = true,
      .KHR_timeline_semaphore = true,     /* syncobj con timeline en nouveau */
      .KHR_uniform_buffer_standard_layout = true,
      .EXT_extended_dynamic_state = true,
      .EXT_extended_dynamic_state2 = true,
      .EXT_conditional_rendering = true,  /* extensiones: condicional */
      .EXT_host_query_reset = true,
      .EXT_primitives_generated_query = true, /* xfb: generadas */
#ifdef TVK_USE_WSI_PLATFORM
      .KHR_swapchain = true,
#endif
   };
}

static void
tvk_get_device_features(struct vk_features *f)
{
   /* Se va encendiendo según funcione cada cosa (cada una con su prueba en pruebas/triangulo.c) */
   *f = (struct vk_features) {
      .robustBufferAccess = true,         /* robusto: ssbo, vertices */
      .sampleRateShading = true,          /* muestras: por_muestra */
      .geometryShader = true,             /* geometria */
      .multiViewport = true,              /* geometria: viewports */
      .shaderTessellationAndGeometryPointSize = true, /* geometria: tam_punto */
      .fullDrawIndexUint32 = true,
      .multiDrawIndirect = true,          /* indirecto, inst_indices */
      .drawIndirectFirstInstance = true,  /* indirecto */
      .independentBlend = true,           /* estado: blend_indep */
      .fillModeNonSolid = true,           /* estado: lineas_poligono, puntos_poligono */
      .depthClamp = true,                 /* estado: depth_clamp */
      .depthBiasClamp = true,             /* estado: bias_clamp */
      .wideLines = true,                  /* estado: lineas_anchas */
      .logicOp = true,                    /* estado: logic_op */
      .depthBounds = true,                /* estado: depth_bounds */
      .samplerAnisotropy = true,          /* estado: anisotropia */
      .largePoints = true,                /* estado: puntos */
      .shaderClipDistance = true,         /* estado: recorte */
      .shaderInt64 = true,                /* v11: int64 (nir_lower_int64 a 32 bits) */
      /* índices calculados en arrays de descriptores: cadena de if en NIR (imagenes: indices) */
      .shaderUniformBufferArrayDynamicIndexing = true,
      .shaderSampledImageArrayDynamicIndexing = true,
      .shaderStorageBufferArrayDynamicIndexing = true,
      .shaderStorageImageArrayDynamicIndexing = true,
      .shaderCullDistance = true,         /* estado: eliminacion */
      .imageCubeArray = true,             /* triangulo: cubo_array */
      .textureCompressionBC = true,       /* triangulo: bc1; formatos: bc7, bc6h (BC6H/BC7 emulados) */
      .dualSrcBlend = true,               /* estado: doble_fuente */
      .alphaToOne = true,                 /* muestras: alfa_uno, alfa_uno_1 */
      .shaderImageGatherExtended = true,  /* triangulo: gather (desplazamiento calculado) */
      .shaderStorageImageExtendedFormats = true, /* imagenes: formatos */
      .shaderStorageImageReadWithoutFormat = true,  /* imagenes: sin_formato (se elige al ejecutar) */
      .shaderStorageImageWriteWithoutFormat = true, /* imagenes: sin_formato */
      .occlusionQueryPrecise = true,      /* triangulo: consultas (cuenta exacta) */
      .inheritedQueries = true,           /* triangulo: consulta_sec (los secundarios se reproducen en el primario) */
      .pipelineStatisticsQuery = true,    /* geometria y v11: estadisticas */
      .transformFeedback = true,          /* xfb */

      /* Vulkan 1.1 */
      .multiview = true,                  /* geometria: multiview */
      .shaderDrawParameters = true,       /* triangulo: instancias (gl_BaseInstance, gl_DrawID) */

      /* extensiones (pruebas/extensiones.c) */
      .dynamicRendering = true,           /* dinamico */
      .imagelessFramebuffer = true,       /* sin_imagenes */
      .extendedDynamicState = true,       /* dinamico */
      .extendedDynamicState2 = true,      /* dinamico: descarte, reinicio */
      .extendedDynamicState2LogicOp = true,   /* extensiones: logica (el logic op se emite en cada draw) */
      .timelineSemaphore = true,          /* timeline */
      .samplerMirrorClampToEdge = true,   /* estado: espejo */
      .hostQueryReset = true,             /* reset */
      .conditionalRendering = true,       /* condicional */
      .inheritedConditionalRendering = true, /* condicional: secundario (se reproduce en el primario) */
      .indexTypeUint8 = true,             /* u8 */
      .formatA4R4G4B4 = true,             /* 4444_formats */
      .formatA4B4G4R4 = true,
      .customBorderColors = true,         /* custom_border_color: la TSC guarda el color tal cual */
      .customBorderColorWithoutFormat = true,
      .maintenance4 = true,               /* los pipelines no guardan el layout */
      .depthClipEnable = true,            /* depth_clip_enable: sin recorte = DEPTH_CLAMP */
      .provokingVertexLast = true,        /* provoking_vertex: PROVOKING_VERTEX_LAST */
      .bresenhamLines = true,             /* line_rasterization: lo normal de nv50 */
      .smoothLines = true,                /* LINE_SMOOTH_ENABLE */
      .stippledBresenhamLines = true,     /* LINE_STIPPLE */
      .stippledSmoothLines = true,
      .shaderDemoteToHelperInvocation = true,   /* DISCARD de nv50 ya es demote */
      .vertexInputDynamicState = true,    /* los atributos se emiten de dyn->vi en cada draw */
      .synchronization2 = true,
      .shaderTerminateInvocation = true,  /* demote + salir */
      .primitiveTopologyListRestart = true,
      .shaderZeroInitializeWorkgroupMemory = true,
      .shaderExpectAssume = true,
      .colorWriteEnable = true,           /* COLOR_MASK se emite en cada draw */
      .shaderIntegerDotProduct = true,    /* nir lo baja a multiplicaciones y sumas */
      .pipelineCreationCacheControl = true,
      .inlineUniformBlock = true,         /* un BO por conjunto, visto como un UBO */
      .robustImageAccess = true,
      .bufferDeviceAddress = true,        /* ranura g[] y textura que cubren las direcciones bajas */
      .vulkanMemoryModel = true,          /* las barreras con ámbito ya las trata el codegen (MEMBAR CTA/GL) */
      .vulkanMemoryModelDeviceScope = true,
      .privateData = true,
      .texelBufferAlignment = true,
      .subgroupSizeControl = true,        /* un subgrupo = una invocación: el único tamaño es 1 */
      .computeFullSubgroups = true,
      .robustBufferAccess2 = true,        /* SSBO: límite exacto en el shader; UBO: c[] cortado a 256 */
      .nullDescriptor = true,
      .memoryMapPlaced = true,            /* mmap MAP_FIXED de toda la memoria */
      .memoryUnmapReserve = true,
      .primitivesGeneratedQuery = true,   /* xfb: generadas */
      .primitivesGeneratedQueryWithRasterizerDiscard = true,
      .vertexAttributeInstanceRateDivisor = true,     /* divisor */
      .vertexAttributeInstanceRateZeroDivisor = true, /* divisor: 0 → UINT32_MAX */
      .uniformBufferStandardLayout = true,
      .separateDepthStencilLayouts = true,
      .shaderSubgroupExtendedTypes = true,  /* sin tipos de 8, 16 ni 64 bits: no cambia nada */
      .drawIndirectCount = true,          /* triangulo: ind_cuenta */
   };
}

static void
tvk_get_device_properties(const struct tvk_instance *instance,
                          const struct tvk_physical_device *pdev,
                          struct vk_properties *p)
{
   const VkSampleCountFlags samples = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
   uint64_t page = 4096;
   os_get_page_size(&page);

   *p = (struct vk_properties) {
      .apiVersion = VK_MAKE_API_VERSION(0, 1, 3, VK_HEADER_VERSION),
      .driverVersion = vk_get_driver_version(),
      .vendorID = TVK_VENDOR_ID,
      .deviceID = pdev->pci_device,
      /* MCP89/MCP79 son integradas (memoria compartida); GT21x son tarjetas */
      .deviceType = pdev->chipset == 0xaf || pdev->chipset == 0xaa || pdev->chipset == 0xac ?
                    VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU :
                    VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU,

      .maxImageDimension1D = 8192,
      .maxImageDimension2D = 8192,
      .maxImageDimension3D = 2048,
      .maxImageDimensionCube = 8192,
      .maxImageArrayLayers = 512,
      .maxTexelBufferElements = 128 * 1024 * 1024,
      .maxUniformBufferRange = 65536,
      .maxStorageBufferRange = 128 * 1024 * 1024,
      .maxPushConstantsSize = 128,
      .maxMemoryAllocationCount = 4096,
      .maxSamplerAllocationCount = 4000,
      .maxCustomBorderColorSamplers = 4000,
      .maxBufferSize = 1ull << 31,       /* maintenance4 */
      .provokingVertexModePerPipeline = true,
      .lineSubPixelPrecisionBits = 8,
      .bufferImageGranularity = 0x10000,
      .sparseAddressSpaceSize = 0,
      .maxBoundDescriptorSets = 4,
      .maxPerStageDescriptorSamplers = 16,
      .maxPerStageDescriptorUniformBuffers = 12,
      .maxPerStageDescriptorStorageBuffers = 4,
      .maxPerStageDescriptorSampledImages = 16,
      .maxPerStageDescriptorStorageImages = 4,
      .maxPerStageDescriptorInputAttachments = 4,
      .maxPerStageResources = 128,
      .maxDescriptorSetSamplers = 96,
      .maxDescriptorSetUniformBuffers = 72,
      .maxDescriptorSetUniformBuffersDynamic = 8,
      .maxDescriptorSetStorageBuffers = 24,
      .maxDescriptorSetStorageBuffersDynamic = 4,
      .maxDescriptorSetSampledImages = 96,
      .maxDescriptorSetStorageImages = 24,
      .maxDescriptorSetInputAttachments = 4,
      .maxVertexInputAttributes = 16,
      .maxVertexInputBindings = 16,
      .maxVertexInputAttributeOffset = 2047,
      .maxVertexInputBindingStride = 2048,
      .maxVertexOutputComponents = 64,
      .maxGeometryShaderInvocations = 32,         /* repetidas en un bucle dentro del shader */
      .maxGeometryInputComponents = 64,
      .maxGeometryOutputComponents = 64,
      .maxGeometryOutputVertices = 256,
      .maxGeometryTotalOutputComponents = 1024,
      .maxFragmentInputComponents = 64,
      .maxFragmentOutputAttachments = 8,
      .maxFragmentDualSrcAttachments = 1,
      .maxFragmentCombinedOutputResources = 8 + 4 + 4,
      .maxComputeSharedMemorySize = 16384,   /* en realidad 16 KiB − 32 B: s[0..0x20] son del grid */
      .maxComputeWorkGroupCount = { 65535, 65535, 65535 },
      .maxComputeWorkGroupInvocations = 512,
      .maxComputeWorkGroupSize = { 512, 512, 64 },
      .subPixelPrecisionBits = 8,
      .subTexelPrecisionBits = 8,
      .mipmapPrecisionBits = 8,
      .maxDrawIndexedIndexValue = UINT32_MAX,
      .maxDrawIndirectCount = UINT32_MAX,
      .maxSamplerLodBias = 15,
      .maxSamplerAnisotropy = 16,
      .maxViewports = 16,
      .maxViewportDimensions = { 8192, 8192 },
      .viewportBoundsRange = { -16384, 16384 },
      .viewportSubPixelBits = 8,
      .minMemoryMapAlignment = page,
      .minTexelBufferOffsetAlignment = 256,     /* los de almacenamiento van en ranuras g[] */
      .minUniformBufferOffsetAlignment = 256,
      .minStorageBufferOffsetAlignment = 256,   /* las ranuras g[] del cálculo, como los UBO */
      .minTexelOffset = -8,
      .maxTexelOffset = 7,
      .minTexelGatherOffset = -8,
      .maxTexelGatherOffset = 7,
      .minInterpolationOffset = -0.5,
      .maxInterpolationOffset = 0.4375,
      .subPixelInterpolationOffsetBits = 4,
      .maxFramebufferWidth = 8192,
      .maxFramebufferHeight = 8192,
      .maxFramebufferLayers = 512,
      .framebufferColorSampleCounts = samples,
      .framebufferDepthSampleCounts = samples,
      .framebufferStencilSampleCounts = samples,
      .framebufferNoAttachmentsSampleCounts = samples,
      .maxColorAttachments = 8,
      .sampledImageColorSampleCounts = samples,
      .sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .sampledImageDepthSampleCounts = samples,
      .sampledImageStencilSampleCounts = samples,
      .storageImageSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxSampleMaskWords = 1,
      .timestampComputeAndGraphics = true,
      .timestampPeriod = 1.0f,
      .maxClipDistances = 8,
      .maxCullDistances = 8,
      .maxCombinedClipAndCullDistances = 8,
      .discreteQueuePriorities = 2,
      .pointSizeRange = { 1.0, 63.375 },
      .lineWidthRange = { 1.0, 10.0 },
      .pointSizeGranularity = 0.0625,
      .lineWidthGranularity = 0.125,
      .strictLines = false,
      .standardSampleLocations = true,

      /* VK_EXT_transform_feedback: un flujo; con varios buffers el paso es num_attribs·4 (máximo 64
       * atributos) y el mapa de STRMOUT tiene 128 */
      .maxTransformFeedbackStreams = 1,
      .maxTransformFeedbackBuffers = 4,
      .maxTransformFeedbackBufferSize = UINT32_MAX,
      .maxTransformFeedbackStreamDataSize = 512,
      .maxTransformFeedbackBufferDataSize = 256,
      .maxTransformFeedbackBufferDataStride = 256,
      .transformFeedbackQueries = true,   /* xfb: consulta */
      .transformFeedbackStreamsLinesTriangles = false,
      .transformFeedbackRasterizationStreamSelect = false,
      .transformFeedbackDraw = true,
      .optimalBufferCopyOffsetAlignment = 1,
      .optimalBufferCopyRowPitchAlignment = 1,
      .nonCoherentAtomSize = 64,

      /* Vulkan 1.1 */
      .deviceNodeMask = 0,
      .deviceLUIDValid = false,
      .subgroupSize = 1,                  /* sin vote ni ballot: un subgrupo = una invocación */
      .subgroupSupportedStages = VK_SHADER_STAGE_COMPUTE_BIT,
      .subgroupSupportedOperations = VK_SUBGROUP_FEATURE_BASIC_BIT,
      .subgroupQuadOperationsInAllStages = false,
      .pointClippingBehavior = VK_POINT_CLIPPING_BEHAVIOR_ALL_CLIP_PLANES,
      .maxMultiviewViewCount = 8,         /* calculo/triangulo: multiview (un draw por vista) */
      .maxMultiviewInstanceIndex = (1u << 27) - 1,
      .protectedNoFault = false,
      .maxPerSetDescriptors = 1024,
      .maxMemoryAllocationSize = 1u << 31,

      /* Vulkan 1.2 */
      .driverID = VK_DRIVER_ID_MESA_NVK, /* no hay un identificador propio registrado */
      .conformanceVersion = (VkConformanceVersion) { 0, 0, 0, 0 },
      .denormBehaviorIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE,
      .roundingModeIndependence = VK_SHADER_FLOAT_CONTROLS_INDEPENDENCE_NONE,
      .maxTimelineSemaphoreValueDifference = UINT64_MAX,
      .framebufferIntegerColorSampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxPushDescriptors = 32,
      .maxVertexAttribDivisor = UINT32_MAX,
      .supportsNonZeroFirstInstance = true,
      .supportedDepthResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
      .supportedStencilResolveModes = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT,
      .independentResolveNone = true,   /* el aspecto con NONE se guarda y se repone */
      .independentResolve = true,       /* con un solo modo no hay más combinaciones que con NONE */

      /* Vulkan 1.3: los bloques inline de un conjunto ocupan una sola ranura de UBO */
      .maxInlineUniformBlockSize = 4096,
      .maxPerStageDescriptorInlineUniformBlocks = 4,
      .maxPerStageDescriptorUpdateAfterBindInlineUniformBlocks = 4,
      .maxDescriptorSetInlineUniformBlocks = 4,
      .maxDescriptorSetUpdateAfterBindInlineUniformBlocks = 4,
      .maxInlineUniformTotalSize = 4 * 4096,
      .minSubgroupSize = 1,
      .maxSubgroupSize = 1,
      .maxComputeWorkgroupSubgroups = 512,
      .requiredSubgroupSizeStages = VK_SHADER_STAGE_COMPUTE_BIT,
      .storageTexelBufferOffsetAlignmentBytes = 256,
      .storageTexelBufferOffsetSingleTexelAlignment = false,
      .uniformTexelBufferOffsetAlignmentBytes = 256,
      .uniformTexelBufferOffsetSingleTexelAlignment = false,
      .robustStorageBufferAccessSizeAlignment = 4,
      .robustUniformBufferAccessSizeAlignment = 256,
      .pciDomain = pdev->pci_domain,
      .pciBus = pdev->pci_bus,
      .pciDevice = pdev->pci_dev,
      .pciFunction = pdev->pci_func,
      .minPlacedMemoryMapAlignment = 4096,
   };

   snprintf(p->deviceName, sizeof(p->deviceName), "NVIDIA %s (NV%02X, tesla)",
            pdev->chipset == 0xaf ? "GeForce 320M (MCP89)" : tvk_chipset_name(pdev->chipset),
            pdev->chipset);
   snprintf(p->driverName, VK_MAX_DRIVER_NAME_SIZE, "tesla");
   snprintf(p->driverInfo, VK_MAX_DRIVER_INFO_SIZE,
            "Mesa " PACKAGE_VERSION MESA_GIT_SHA1 " · driver Vulkan para Tesla (nouveau, experimental)");

   memcpy(p->pipelineCacheUUID, instance->driver_build_sha, VK_UUID_SIZE);
   memcpy(p->shaderBinaryUUID, instance->driver_build_sha, VK_UUID_SIZE);
   p->shaderBinaryVersion = 0;
   memcpy(p->driverUUID, instance->driver_build_sha, VK_UUID_SIZE);
   /* como nv_device_uuid (el nouveau de OpenGL): Wine empareja por UUID la GPU de Vulkan con la de EGL, y si no
    * coinciden ve dos y no llega a leer la configuración de las pantallas */
   memset(p->deviceUUID, 0, VK_UUID_SIZE);
   memcpy(p->deviceUUID, &(uint16_t){ pdev->chipset }, 2);
   memcpy(p->deviceUUID + 2, &(uint16_t){ TVK_VENDOR_ID }, 2);
   memcpy(p->deviceUUID + 4, &(uint16_t){ pdev->pci_device }, 2);
   memcpy(p->deviceUUID + 6, &pdev->pci_domain, 2);
   p->deviceUUID[8] = pdev->pci_bus;
   p->deviceUUID[9] = pdev->pci_dev;
   p->deviceUUID[10] = pdev->pci_func;
}

VkResult
tvk_create_drm_physical_device(struct vk_instance *vk_instance,
                               struct _drmDevice *drm_device,
                               struct vk_physical_device **out)
{
   struct tvk_instance *instance = (struct tvk_instance *)vk_instance;
   VkResult result;

   if (!(drm_device->available_nodes & (1 << DRM_NODE_RENDER)) ||
       drm_device->bustype != DRM_BUS_PCI ||
       drm_device->deviceinfo.pci->vendor_id != TVK_VENDOR_ID)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   const char *path = drm_device->nodes[DRM_NODE_RENDER];
   int fd = open(path, O_RDWR | O_CLOEXEC);
   if (fd < 0)
      return VK_ERROR_INCOMPATIBLE_DRIVER;

   drmVersionPtr version = drmGetVersion(fd);
   bool is_nouveau = version && strcmp(version->name, "nouveau") == 0;
   drmFreeVersion(version);

   uint64_t chipset = 0;
   if (!is_nouveau || tvk_drm_getparam(fd, NOUVEAU_GETPARAM_CHIPSET_ID, &chipset) ||
       !tvk_chipset_supported(chipset)) {
      close(fd);
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   struct tvk_physical_device *pdev =
      vk_zalloc(&instance->vk.alloc, sizeof(*pdev), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!pdev) {
      close(fd);
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   uint64_t v;
   pdev->chipset = chipset;
   pdev->pci_device = drm_device->deviceinfo.pci->device_id;
   pdev->pci_domain = drm_device->businfo.pci->domain;
   pdev->pci_bus = drm_device->businfo.pci->bus;
   pdev->pci_dev = drm_device->businfo.pci->dev;
   pdev->pci_func = drm_device->businfo.pci->func;
   if (!tvk_drm_getparam(fd, NOUVEAU_GETPARAM_FB_SIZE, &v))
      pdev->vram_size = v;
   if (!tvk_drm_getparam(fd, NOUVEAU_GETPARAM_AGP_SIZE, &v))
      pdev->gart_size = v;
   if (!tvk_drm_getparam(fd, NOUVEAU_GETPARAM_VRAM_BAR_SIZE, &v))
      pdev->bar_size = v;
   snprintf(pdev->render_path, sizeof(pdev->render_path), "%s", path);

   struct stat st;
   if (stat(path, &st) == 0)
      pdev->render_dev = st.st_rdev;

   struct vk_physical_device_dispatch_table dispatch_table;
   vk_physical_device_dispatch_table_from_entrypoints(&dispatch_table,
                                                      &tvk_physical_device_entrypoints, true);
   vk_physical_device_dispatch_table_from_entrypoints(&dispatch_table,
                                                      &wsi_physical_device_entrypoints, false);

   struct vk_device_extension_table extensions;
   tvk_get_device_extensions(&extensions);
   struct vk_features features;
   tvk_get_device_features(&features);
   struct vk_properties properties;
   tvk_get_device_properties(instance, pdev, &properties);
   properties.drmHasRender = true;
   properties.drmRenderMajor = major(pdev->render_dev);
   properties.drmRenderMinor = minor(pdev->render_dev);

   result = vk_physical_device_init(&pdev->vk, &instance->vk, &extensions, &features,
                                    &properties, &dispatch_table);
   if (result != VK_SUCCESS) {
      vk_free(&instance->vk.alloc, pdev);
      close(fd);
      return result;
   }

   /* Memoria. La 320M no tiene memoria propia: «VRAM» son los MB que el firmware reserva de la RAM
    * (256 MB) y GART es el resto de la RAM. Las dos son igual de rápidas para la gráfica. */
   uint64_t sys_heap = 0;
   os_get_total_physical_memory(&sys_heap);
   sys_heap = sys_heap / 4 * 3;   /* como los demás drivers: no prometer toda la RAM */

   /* Tipos de memoria. En Tesla el tipo de almacenamiento (lineal, color en mosaico, Z16…) va en el BO,
    * no en la imagen: hay un tipo Vulkan por cada uno y cada imagen pide el suyo (memoryTypeBits).
    * Orden de la especificación: primero los que tienen menos propiedades. */
   if (pdev->vram_size) {
      uint32_t vram_heap = pdev->heap_count++;
      pdev->heaps[vram_heap] = (VkMemoryHeap) {
         .size = pdev->vram_size,
         .flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT,
      };
      pdev->mem[pdev->type_count] = (struct tvk_mem_type) { NOUVEAU_GEM_DOMAIN_VRAM, 0 };
      pdev->types[pdev->type_count++] = (VkMemoryType) {
         .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
         .heapIndex = vram_heap,
      };
      for (unsigned k = 0; k < TVK_TILED_KIND_COUNT; k++) {
         pdev->mem[pdev->type_count] = (struct tvk_mem_type) {
            NOUVEAU_GEM_DOMAIN_VRAM, tvk_tiled_kinds[k] };
         pdev->types[pdev->type_count++] = (VkMemoryType) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
            .heapIndex = vram_heap,
         };
      }
      if (pdev->bar_size >= pdev->vram_size) {
         pdev->mem[pdev->type_count] = (struct tvk_mem_type) { NOUVEAU_GEM_DOMAIN_VRAM, 0 };
         pdev->types[pdev->type_count++] = (VkMemoryType) {
            .propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            .heapIndex = vram_heap,
         };
      }
   }
   uint32_t sys = pdev->heap_count++;
   pdev->heaps[sys] = (VkMemoryHeap) { .size = sys_heap, .flags = 0 };
   pdev->mem[pdev->type_count] = (struct tvk_mem_type) { NOUVEAU_GEM_DOMAIN_GART, 0 };
   pdev->types[pdev->type_count++] = (VkMemoryType) {
      .propertyFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                       VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                       VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
      .heapIndex = sys,
   };

   /* Sincronización con syncobj del DRM (nouveau los tiene desde Linux 6.6) */
   pdev->syncobj_type = vk_drm_syncobj_get_type(fd);
   uint32_t n = 0;
   if (pdev->syncobj_type.features)
      pdev->sync_types[n++] = &pdev->syncobj_type;
   pdev->sync_types[n] = NULL;
   pdev->vk.supported_sync_types = pdev->sync_types;

   /* Presentación: siempre con copia a un buffer lineal (el compositor no sabe leer nuestro mosaico,
    * no hay modificadores DRM en Tesla) que se pasa como dma-buf */
   result = wsi_device_init(&pdev->wsi_device, tvk_physical_device_to_handle(pdev), tvk_wsi_proc_addr,
                            &instance->vk.alloc, -1, NULL,
                            &(struct wsi_device_options) { .sw_device = false });
   if (result != VK_SUCCESS) {
      vk_physical_device_finish(&pdev->vk);
      vk_free(&instance->vk.alloc, pdev);
      close(fd);
      return result;
   }
   pdev->wsi_device.supports_scanout = false;
   pdev->wsi_device.supports_modifiers = false;
   /* BGRA8 primero: con RGBA16F (lo que elige vkcube si va antes) se mueve el doble de memoria */
   pdev->wsi_device.force_bgra8_unorm_first = true;
   pdev->vk.wsi_device = &pdev->wsi_device;

#ifdef ENABLE_SHADER_CACHE
   /* caché de shaders en disco (~/.cache/mesa_shader_cache_db): la clave es la compilación del driver */
   char renderer[16], build_id[41];
   snprintf(renderer, sizeof(renderer), "tesla_%02x", pdev->chipset);
   for (unsigned i = 0; i < 20; i++)
      snprintf(build_id + 2 * i, 3, "%02x", instance->driver_build_sha[i]);
   pdev->vk.disk_cache = disk_cache_create(renderer, build_id, 0);
#endif

   close(fd);
   *out = &pdev->vk;
   return VK_SUCCESS;
}

void
tvk_physical_device_destroy(struct vk_physical_device *vk_pdev)
{
   struct tvk_physical_device *pdev = container_of(vk_pdev, struct tvk_physical_device, vk);
   pdev->vk.wsi_device = NULL;
   wsi_device_finish(&pdev->wsi_device, &pdev->vk.instance->alloc);
#ifdef ENABLE_SHADER_CACHE
   if (pdev->vk.disk_cache)
      disk_cache_destroy(pdev->vk.disk_cache);
   pdev->vk.disk_cache = NULL;
#endif
   vk_physical_device_finish(&pdev->vk);
   vk_free(&pdev->vk.instance->alloc, pdev);
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetPhysicalDeviceMemoryProperties2(VkPhysicalDevice physicalDevice,
                                       VkPhysicalDeviceMemoryProperties2 *pMemoryProperties)
{
   VK_FROM_HANDLE(tvk_physical_device, pdev, physicalDevice);
   VkPhysicalDeviceMemoryProperties *p = &pMemoryProperties->memoryProperties;

   p->memoryHeapCount = pdev->heap_count;
   for (uint32_t i = 0; i < pdev->heap_count; i++)
      p->memoryHeaps[i] = pdev->heaps[i];
   p->memoryTypeCount = pdev->type_count;
   for (uint32_t i = 0; i < pdev->type_count; i++)
      p->memoryTypes[i] = pdev->types[i];

   vk_foreach_struct(stype, ext, pMemoryProperties->pNext) {
      switch (stype) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT: {
         /* uso: lo que ha asignado este proceso; presupuesto: el montón (el del sistema, como mucho lo usado más
          * lo libre en la RAM) */
         VkPhysicalDeviceMemoryBudgetPropertiesEXT *b = (void *)ext;
         uint64_t libre = 0;
         os_get_available_system_memory(&libre);
         for (uint32_t i = 0; i < VK_MAX_MEMORY_HEAPS; i++) {
            if (i >= pdev->heap_count) {
               b->heapBudget[i] = b->heapUsage[i] = 0;
               continue;
            }
            const uint64_t usado = p_atomic_read(&pdev->heap_used[i]);
            b->heapUsage[i] = usado;
            b->heapBudget[i] = pdev->heaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? pdev->heaps[i].size :
                               MIN2(pdev->heaps[i].size, usado + libre);
         }
         break;
      }
      default:
         vk_debug_ignored_stype(stype);
         break;
      }
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetPhysicalDeviceQueueFamilyProperties2(VkPhysicalDevice physicalDevice,
                                            uint32_t *pQueueFamilyPropertyCount,
                                            VkQueueFamilyProperties2 *pQueueFamilyProperties)
{
   VK_OUTARRAY_MAKE_TYPED(VkQueueFamilyProperties2, out, pQueueFamilyProperties,
                          pQueueFamilyPropertyCount);

   vk_outarray_append_typed(VkQueueFamilyProperties2, &out, p) {
      p->queueFamilyProperties = (VkQueueFamilyProperties) {
         .queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT,
         .queueCount = 1,
         .timestampValidBits = 64,
         .minImageTransferGranularity = { 1, 1, 1 },
      };
      vk_foreach_struct(stype, ext, p->pNext)
         vk_debug_ignored_stype(stype);
   }
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetPhysicalDeviceSparseImageFormatProperties2(VkPhysicalDevice physicalDevice,
                                                  const VkPhysicalDeviceSparseImageFormatInfo2 *pFormatInfo,
                                                  uint32_t *pPropertyCount,
                                                  VkSparseImageFormatProperties2 *pProperties)
{
   *pPropertyCount = 0;
}

