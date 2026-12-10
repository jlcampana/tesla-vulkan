/*
 * Formatos: los que admite el driver y cómo los entiende el hardware (valores de nv50_formats.c del
 * driver OpenGL). De momento un conjunto pequeño: lo que usan vkcube y las aplicaciones sencillas.
 * SPDX-License-Identifier: MIT
 */
#include "tvk_private.h"

#include "nv50/g80_defs.xml.h"
#include "nv50/g80_texture.xml.h"
#include "nv50/nv50_3d.xml.h"
#include "vk_format.h"

#define TIC(sz, t0, t1, t2, t3, r, g, b, a)                                 \
   (sz | (G80_TIC_TYPE_##t0 << G80_TIC_0_R_DATA_TYPE__SHIFT) |               \
    (G80_TIC_TYPE_##t1 << G80_TIC_0_G_DATA_TYPE__SHIFT) |                    \
    (G80_TIC_TYPE_##t2 << G80_TIC_0_B_DATA_TYPE__SHIFT) |                    \
    (G80_TIC_TYPE_##t3 << G80_TIC_0_A_DATA_TYPE__SHIFT) |                    \
    (G80_TIC_SOURCE_##r << G80_TIC_0_X_SOURCE__SHIFT) |                      \
    (G80_TIC_SOURCE_##g << G80_TIC_0_Y_SOURCE__SHIFT) |                      \
    (G80_TIC_SOURCE_##b << G80_TIC_0_Z_SOURCE__SHIFT) |                      \
    (G80_TIC_SOURCE_##a << G80_TIC_0_W_SOURCE__SHIFT))

#define C(sz, t, r, g, b, a) TIC(G80_TIC_0_COMPONENTS_SIZES_##sz, t, t, t, t, r, g, b, a)
#define VTX(sz, t) (NV50_3D_VERTEX_ARRAY_ATTRIB_FORMAT_##sz | NV50_3D_VERTEX_ARRAY_ATTRIB_TYPE_##t)

#define RT    TVK_FMT_RT
#define BL    (TVK_FMT_RT | TVK_FMT_BLEND)
#define TX    TVK_FMT_TEX
#define VX    TVK_FMT_VTX

static const struct tvk_format tvk_formats[] = {
   /* color (valores de nv50_formats.c): en memoria de tipo 0x70, salvo los de 128 bits (0x74) */
#define E(vk, bpp, surf, sz, t, r, g, b, a, vtx, fl)                                      \
   { VK_FORMAT_##vk, bpp, bpp == 16 ? 0x74 : 0x70, surf,                                \
     TIC(G80_TIC_0_COMPONENTS_SIZES_##sz, t, t, t, t, r, g, b, a), vtx, fl }
#define SURF(n) G80_SURFACE_FORMAT_##n
#define I       (RT | TX | TVK_FMT_INT)   /* entero: render target sin mezcla, sin filtro lineal */
#define IT      (TX | TVK_FMT_INT)
#define N       (RT | TX)                 /* UNORM/SNORM que el hardware no mezcla */
#define SR      (TX | TVK_FMT_SRGB)
   E(B8G8R8A8_UNORM, 4, SURF(BGRA8_UNORM), A8B8G8R8, UNORM, B, G, R, A, VTX(8_8_8_8, UNORM) | (1u << 31), BL | TX | VX),
   E(B8G8R8A8_SRGB, 4, SURF(BGRA8_SRGB), A8B8G8R8, UNORM, B, G, R, A, 0, BL | SR),
   E(R8G8B8A8_UNORM, 4, SURF(RGBA8_UNORM), A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8_8, UNORM), BL | TX | VX),
   E(R8G8B8A8_SRGB, 4, SURF(RGBA8_SRGB), A8B8G8R8, UNORM, R, G, B, A, 0, BL | SR),
   E(R8G8B8A8_SNORM, 4, SURF(RGBA8_SNORM), A8B8G8R8, SNORM, R, G, B, A, VTX(8_8_8_8, SNORM), N | VX),
   E(R8G8B8A8_UINT, 4, SURF(RGBA8_UINT), A8B8G8R8, UINT, R, G, B, A, VTX(8_8_8_8, UINT), I | VX),
   E(R8G8B8A8_SINT, 4, SURF(RGBA8_SINT), A8B8G8R8, SINT, R, G, B, A, VTX(8_8_8_8, SINT), I | VX),
   E(R8G8B8A8_USCALED, 4, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8_8, USCALED), VX),
   E(R8G8B8A8_SSCALED, 4, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8_8, SSCALED), VX),
   E(A8B8G8R8_UNORM_PACK32, 4, SURF(RGBA8_UNORM), A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8_8, UNORM), BL | TX | VX),
   E(A8B8G8R8_SRGB_PACK32, 4, SURF(RGBA8_SRGB), A8B8G8R8, UNORM, R, G, B, A, 0, BL | SR),
   E(A8B8G8R8_SNORM_PACK32, 4, SURF(RGBA8_SNORM), A8B8G8R8, SNORM, R, G, B, A, VTX(8_8_8_8, SNORM), N | VX),
   E(A8B8G8R8_UINT_PACK32, 4, SURF(RGBA8_UINT), A8B8G8R8, UINT, R, G, B, A, VTX(8_8_8_8, UINT), I | VX),
   E(A8B8G8R8_SINT_PACK32, 4, SURF(RGBA8_SINT), A8B8G8R8, SINT, R, G, B, A, VTX(8_8_8_8, SINT), I | VX),
   E(R8G8B8_UNORM, 3, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8, UNORM), VX),
   E(R8G8B8_SNORM, 3, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8, SNORM), VX),
   E(R8G8B8_UINT, 3, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8, UINT), VX),
   E(R8G8B8_SINT, 3, 0, A8B8G8R8, UNORM, R, G, B, A, VTX(8_8_8, SINT), VX),
   E(R8G8_UNORM, 2, SURF(RG8_UNORM), G8R8, UNORM, R, G, ZERO, ONE_FLOAT, VTX(8_8, UNORM), BL | TX | VX),
   E(R8G8_SNORM, 2, SURF(RG8_SNORM), G8R8, SNORM, R, G, ZERO, ONE_FLOAT, VTX(8_8, SNORM), N | VX),
   E(R8G8_UINT, 2, SURF(RG8_UINT), G8R8, UINT, R, G, ZERO, ONE_INT, VTX(8_8, UINT), I | VX),
   E(R8G8_SINT, 2, SURF(RG8_SINT), G8R8, SINT, R, G, ZERO, ONE_INT, VTX(8_8, SINT), I | VX),
   E(R8G8_SRGB, 2, 0, G8R8, UNORM, R, G, ZERO, ONE_FLOAT, 0, SR),
   E(R8G8_USCALED, 2, 0, G8R8, UNORM, R, G, ZERO, ONE_FLOAT, VTX(8_8, USCALED), VX),
   E(R8G8_SSCALED, 2, 0, G8R8, UNORM, R, G, ZERO, ONE_FLOAT, VTX(8_8, SSCALED), VX),
   E(R8_UNORM, 1, SURF(R8_UNORM), R8, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(8, UNORM), BL | TX | VX),
   E(R8_SNORM, 1, SURF(R8_SNORM), R8, SNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(8, SNORM), N | VX),
   E(R8_UINT, 1, SURF(R8_UINT), R8, UINT, R, ZERO, ZERO, ONE_INT, VTX(8, UINT), I | VX),
   E(R8_SINT, 1, SURF(R8_SINT), R8, SINT, R, ZERO, ZERO, ONE_INT, VTX(8, SINT), I | VX),
   E(R8_SRGB, 1, 0, R8, UNORM, R, ZERO, ZERO, ONE_FLOAT, 0, SR),
   E(R8_USCALED, 1, 0, R8, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(8, USCALED), VX),
   E(R8_SSCALED, 1, 0, R8, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(8, SSCALED), VX),

   /* empaquetados: Vulkan nombra del bit alto al bajo, el hardware (y Gallium) del bajo al alto */
   E(A2B10G10R10_UNORM_PACK32, 4, SURF(RGB10_A2_UNORM), A2B10G10R10, UNORM, R, G, B, A,
     VTX(10_10_10_2, UNORM), BL | TX | VX),
   E(A2R10G10B10_UNORM_PACK32, 4, SURF(BGR10_A2_UNORM), A2B10G10R10, UNORM, B, G, R, A,
     VTX(10_10_10_2, UNORM) | (1u << 31), BL | TX | VX),
   E(A2B10G10R10_UINT_PACK32, 4, SURF(RGB10_A2_UINT), A2B10G10R10, UINT, R, G, B, A,
     VTX(10_10_10_2, UINT), I | VX),
   E(A2R10G10B10_UINT_PACK32, 4, 0, A2B10G10R10, UINT, B, G, R, A,
     VTX(10_10_10_2, UINT) | (1u << 31), IT | VX),
   E(A2B10G10R10_SNORM_PACK32, 4, 0, A2B10G10R10, SNORM, R, G, B, A, VTX(10_10_10_2, SNORM), VX),   /* textura: el hardware la lee UNORM */
   E(A2R10G10B10_SNORM_PACK32, 4, 0, A2B10G10R10, SNORM, B, G, R, A,
     VTX(10_10_10_2, SNORM) | (1u << 31), VX),
   E(B10G11R11_UFLOAT_PACK32, 4, SURF(R11G11B10_FLOAT), BF10GF11RF11, FLOAT, R, G, B, ONE_FLOAT,
     VTX(11_11_10, FLOAT), BL | TX | VX),
   E(E5B9G9R9_UFLOAT_PACK32, 4, 0, E5B9G9R9_SHAREDEXP, FLOAT, R, G, B, ONE_FLOAT, 0, TX),
   E(R5G6B5_UNORM_PACK16, 2, SURF(B5G6R5_UNORM), B5G6R5, UNORM, B, G, R, ONE_FLOAT, 0, BL | TX),
   E(B5G6R5_UNORM_PACK16, 2, 0, B5G6R5, UNORM, R, G, B, ONE_FLOAT, 0, TX),
   E(A1R5G5B5_UNORM_PACK16, 2, SURF(BGR5_A1_UNORM), A1B5G5R5, UNORM, B, G, R, A, 0, BL | TX),
   E(A4R4G4B4_UNORM_PACK16, 2, 0, A4B4G4R4, UNORM, B, G, R, A, 0, TX),
   E(A4B4G4R4_UNORM_PACK16, 2, 0, A4B4G4R4, UNORM, R, G, B, A, 0, TX),
   E(B4G4R4A4_UNORM_PACK16, 2, 0, A4B4G4R4, UNORM, G, B, A, R, 0, TX),
   E(R4G4B4A4_UNORM_PACK16, 2, 0, A4B4G4R4, UNORM, A, B, G, R, 0, TX),

   /* 16 bits por componente */
   E(R16_UNORM, 2, SURF(R16_UNORM), R16, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(16, UNORM), N | VX),
   E(R16_SNORM, 2, SURF(R16_SNORM), R16, SNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(16, SNORM), N | VX),
   E(R16_UINT, 2, SURF(R16_UINT), R16, UINT, R, ZERO, ZERO, ONE_INT, VTX(16, UINT), I | VX),
   E(R16_SINT, 2, SURF(R16_SINT), R16, SINT, R, ZERO, ZERO, ONE_INT, VTX(16, SINT), I | VX),
   E(R16_SFLOAT, 2, SURF(R16_FLOAT), R16, FLOAT, R, ZERO, ZERO, ONE_FLOAT, VTX(16, FLOAT), BL | TX | VX),
   E(R16_USCALED, 2, 0, R16, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(16, USCALED), VX),
   E(R16_SSCALED, 2, 0, R16, UNORM, R, ZERO, ZERO, ONE_FLOAT, VTX(16, SSCALED), VX),
   E(R16G16_UNORM, 4, SURF(RG16_UNORM), R16_G16, UNORM, R, G, ZERO, ONE_FLOAT, VTX(16_16, UNORM), N | VX),
   E(R16G16_SNORM, 4, SURF(RG16_SNORM), R16_G16, SNORM, R, G, ZERO, ONE_FLOAT, VTX(16_16, SNORM), N | VX),
   E(R16G16_UINT, 4, SURF(RG16_UINT), R16_G16, UINT, R, G, ZERO, ONE_INT, VTX(16_16, UINT), I | VX),
   E(R16G16_SINT, 4, SURF(RG16_SINT), R16_G16, SINT, R, G, ZERO, ONE_INT, VTX(16_16, SINT), I | VX),
   E(R16G16_SFLOAT, 4, SURF(RG16_FLOAT), R16_G16, FLOAT, R, G, ZERO, ONE_FLOAT, VTX(16_16, FLOAT), BL | TX | VX),
   E(R16G16_USCALED, 4, 0, R16_G16, UNORM, R, G, ZERO, ONE_FLOAT, VTX(16_16, USCALED), VX),
   E(R16G16_SSCALED, 4, 0, R16_G16, UNORM, R, G, ZERO, ONE_FLOAT, VTX(16_16, SSCALED), VX),
   E(R16G16B16_UNORM, 6, 0, R16_G16, UNORM, R, G, B, A, VTX(16_16_16, UNORM), VX),
   E(R16G16B16_SNORM, 6, 0, R16_G16, UNORM, R, G, B, A, VTX(16_16_16, SNORM), VX),
   E(R16G16B16_UINT, 6, 0, R16_G16, UNORM, R, G, B, A, VTX(16_16_16, UINT), VX),
   E(R16G16B16_SINT, 6, 0, R16_G16, UNORM, R, G, B, A, VTX(16_16_16, SINT), VX),
   E(R16G16B16_SFLOAT, 6, 0, R16_G16, UNORM, R, G, B, A, VTX(16_16_16, FLOAT), VX),
   E(R16G16B16A16_UNORM, 8, SURF(RGBA16_UNORM), R16_G16_B16_A16, UNORM, R, G, B, A, VTX(16_16_16_16, UNORM), N | VX),
   E(R16G16B16A16_SNORM, 8, SURF(RGBA16_SNORM), R16_G16_B16_A16, SNORM, R, G, B, A, VTX(16_16_16_16, SNORM), N | VX),
   E(R16G16B16A16_UINT, 8, SURF(RGBA16_UINT), R16_G16_B16_A16, UINT, R, G, B, A, VTX(16_16_16_16, UINT), I | VX),
   E(R16G16B16A16_SINT, 8, SURF(RGBA16_SINT), R16_G16_B16_A16, SINT, R, G, B, A, VTX(16_16_16_16, SINT), I | VX),
   E(R16G16B16A16_SFLOAT, 8, SURF(RGBA16_FLOAT), R16_G16_B16_A16, FLOAT, R, G, B, A,
     VTX(16_16_16_16, FLOAT), BL | TX | VX),
   E(R16G16B16A16_USCALED, 8, 0, R16_G16_B16_A16, UNORM, R, G, B, A, VTX(16_16_16_16, USCALED), VX),
   E(R16G16B16A16_SSCALED, 8, 0, R16_G16_B16_A16, UNORM, R, G, B, A, VTX(16_16_16_16, SSCALED), VX),

   /* 32 bits por componente */
   E(R32_UINT, 4, SURF(R32_UINT), R32, UINT, R, ZERO, ZERO, ONE_INT, VTX(32, UINT), I | VX),
   E(R32_SINT, 4, SURF(R32_SINT), R32, SINT, R, ZERO, ZERO, ONE_INT, VTX(32, SINT), I | VX),
   E(R32_SFLOAT, 4, SURF(R32_FLOAT), R32, FLOAT, R, ZERO, ZERO, ONE_FLOAT, VTX(32, FLOAT), BL | TX | VX),
   E(R32G32_UINT, 8, SURF(RG32_UINT), R32_G32, UINT, R, G, ZERO, ONE_INT, VTX(32_32, UINT), I | VX),
   E(R32G32_SINT, 8, SURF(RG32_SINT), R32_G32, SINT, R, G, ZERO, ONE_INT, VTX(32_32, SINT), I | VX),
   E(R32G32_SFLOAT, 8, SURF(RG32_FLOAT), R32_G32, FLOAT, R, G, ZERO, ONE_FLOAT, VTX(32_32, FLOAT), BL | TX | VX),
   E(R32G32B32_UINT, 12, 0, R32_G32, UNORM, R, G, B, A, VTX(32_32_32, UINT), VX),
   E(R32G32B32_SINT, 12, 0, R32_G32, UNORM, R, G, B, A, VTX(32_32_32, SINT), VX),
   E(R32G32B32_SFLOAT, 12, 0, R32_G32, UNORM, R, G, B, A, VTX(32_32_32, FLOAT), VX),
   E(R32G32B32A32_UINT, 16, SURF(RGBA32_UINT), R32_G32_B32_A32, UINT, R, G, B, A, VTX(32_32_32_32, UINT), I | VX),
   E(R32G32B32A32_SINT, 16, SURF(RGBA32_SINT), R32_G32_B32_A32, SINT, R, G, B, A, VTX(32_32_32_32, SINT), I | VX),
   E(R32G32B32A32_SFLOAT, 16, SURF(RGBA32_FLOAT), R32_G32_B32_A32, FLOAT, R, G, B, A,
     VTX(32_32_32_32, FLOAT), BL | TX | VX),
#undef E
#undef SURF
#undef I
#undef IT
#undef N
#undef SR

   /* comprimidos (BC1–BC5; BC6H/BC7 solo los tiene Fermi): bloques de 4×4, en memoria 0x70 como nv50 */
#define BC(vk, bytes, sz, t, r, g, b, a, fl) \
   { VK_FORMAT_##vk, bytes, 0x70, 0, TIC(G80_TIC_0_COMPONENTS_SIZES_##sz, t, t, t, t, r, g, b, a), 0, TX | (fl), 4 }
   BC(BC1_RGB_UNORM_BLOCK, 8, DXT1, UNORM, R, G, B, ONE_FLOAT, 0),
   BC(BC1_RGB_SRGB_BLOCK, 8, DXT1, UNORM, R, G, B, ONE_FLOAT, TVK_FMT_SRGB),
   BC(BC1_RGBA_UNORM_BLOCK, 8, DXT1, UNORM, R, G, B, A, 0),
   BC(BC1_RGBA_SRGB_BLOCK, 8, DXT1, UNORM, R, G, B, A, TVK_FMT_SRGB),
   BC(BC2_UNORM_BLOCK, 16, DXT23, UNORM, R, G, B, A, 0),
   BC(BC2_SRGB_BLOCK, 16, DXT23, UNORM, R, G, B, A, TVK_FMT_SRGB),
   BC(BC3_UNORM_BLOCK, 16, DXT45, UNORM, R, G, B, A, 0),
   BC(BC3_SRGB_BLOCK, 16, DXT45, UNORM, R, G, B, A, TVK_FMT_SRGB),
   BC(BC4_UNORM_BLOCK, 8, DXN1, UNORM, R, ZERO, ZERO, ONE_FLOAT, 0),
   BC(BC4_SNORM_BLOCK, 8, DXN1, SNORM, R, ZERO, ZERO, ONE_FLOAT, 0),
   BC(BC5_UNORM_BLOCK, 16, DXN2, UNORM, R, G, ZERO, ONE_FLOAT, 0),
   BC(BC5_SNORM_BLOCK, 16, DXN2, SNORM, R, G, ZERO, ONE_FLOAT, 0),
#undef BC
   /* BC6H y BC7 (sin ellos no hay textureCompressionBC): emulados, descomprimidos en memoria (RGBA16F y RGBA8;
    * el formato de superficie es para que el motor 2D los lea en BlitImage) */
   { VK_FORMAT_BC7_UNORM_BLOCK, 4, 0x70, G80_SURFACE_FORMAT_RGBA8_UNORM, C(A8B8G8R8, UNORM, R, G, B, A), 0,
     TX | TVK_FMT_EMUL, 0 },
   { VK_FORMAT_BC7_SRGB_BLOCK, 4, 0x70, G80_SURFACE_FORMAT_RGBA8_SRGB, C(A8B8G8R8, UNORM, R, G, B, A), 0,
     TX | TVK_FMT_SRGB | TVK_FMT_EMUL, 0 },
   { VK_FORMAT_BC6H_UFLOAT_BLOCK, 8, 0x70, G80_SURFACE_FORMAT_RGBA16_FLOAT,
     C(R16_G16_B16_A16, FLOAT, R, G, B, ONE_FLOAT), 0, TX | TVK_FMT_EMUL, 0 },
   { VK_FORMAT_BC6H_SFLOAT_BLOCK, 8, 0x70, G80_SURFACE_FORMAT_RGBA16_FLOAT,
     C(R16_G16_B16_A16, FLOAT, R, G, B, ONE_FLOAT), 0, TX | TVK_FMT_EMUL, 0 },

   /* profundidad: cada una con su tipo de memoria. Al muestrearla, Vulkan da (D, 0, 0, 1) */
   { VK_FORMAT_D16_UNORM, 2, 0x6c, G80_ZETA_FORMAT_Z16_UNORM,
     TIC(G200_TIC_0_COMPONENTS_SIZES_Z16, UNORM, UINT, UINT, UINT, R, ZERO, ZERO, ONE_FLOAT), 0,
     TVK_FMT_ZS | TX },
   { VK_FORMAT_D32_SFLOAT, 4, 0x40, G80_ZETA_FORMAT_Z32_FLOAT,
     TIC(G80_TIC_0_COMPONENTS_SIZES_ZF32, FLOAT, UINT, UINT, UINT, R, ZERO, ZERO, ONE_FLOAT), 0,
     TVK_FMT_ZS | TX },
   { VK_FORMAT_D24_UNORM_S8_UINT, 4, 0x18, G80_ZETA_FORMAT_S8_Z24_UNORM,
     TIC(G80_TIC_0_COMPONENTS_SIZES_Z24S8, UINT, UNORM, UINT, UINT, G, ZERO, ZERO, ONE_FLOAT), 0,
     TVK_FMT_ZS | TVK_FMT_STENCIL | TX },
   { VK_FORMAT_X8_D24_UNORM_PACK32, 4, 0x18, G80_ZETA_FORMAT_S8_Z24_UNORM,
     TIC(G80_TIC_0_COMPONENTS_SIZES_Z24S8, UINT, UNORM, UINT, UINT, G, ZERO, ZERO, ONE_FLOAT), 0,
     TVK_FMT_ZS | TX },
};

/* Vista de solo estarcido de D24S8 (la palabra es Z24 << 8 | S8): el byte bajo como entero (S8X24_UINT de nv50) */
const uint32_t tvk_tic_estarcido = C(G24R8, UINT, R, ZERO, ZERO, ONE_INT);

const struct tvk_format *
tvk_format(VkFormat format)
{
   for (unsigned i = 0; i < ARRAY_SIZE(tvk_formats); i++) {
      if (tvk_formats[i].vk == format)
         return &tvk_formats[i];
   }
   return NULL;
}

/* Imágenes de almacenamiento: los formatos que el codegen sabe empaquetar (TexInstruction::formatTable).
 * 1 = carga y escritura, 2 = también atómicos */
unsigned
tvk_format_storage(VkFormat format)
{
   switch (format) {
   case VK_FORMAT_R32_UINT:
   case VK_FORMAT_R32_SINT:
      return 2;
   case VK_FORMAT_R32G32B32A32_SFLOAT: case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_B10G11R11_UFLOAT_PACK32: case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R16_SFLOAT:
   case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_A2B10G10R10_UINT_PACK32:
   case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R32G32_UINT: case VK_FORMAT_R16G16_UINT:
   case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R8_UINT:
   case VK_FORMAT_R32G32B32A32_SINT: case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R8G8B8A8_SINT:
   case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R8G8_SINT:
   case VK_FORMAT_R16_SINT: case VK_FORMAT_R8_SINT:
   case VK_FORMAT_R16G16B16A16_UNORM: case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R16G16_UNORM: case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R16_UNORM: case VK_FORMAT_R8_UNORM:
   case VK_FORMAT_R16G16B16A16_SNORM: case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_R16G16_SNORM:
   case VK_FORMAT_R8G8_SNORM: case VK_FORMAT_R16_SNORM: case VK_FORMAT_R8_SNORM:
   case VK_FORMAT_B8G8R8A8_UNORM:
      return 1;
   default:
      return 0;
   }
}

/* Formatos de almacenamiento como enum pipe_format (para las imágenes sin formato del shader) */
unsigned
tvk_storage_pipe_formats(enum pipe_format *out, unsigned max)
{
   unsigned n = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(tvk_formats) && n < max; i++) {
      if ((tvk_formats[i].flags & TVK_FMT_TEX) && tvk_format_storage(tvk_formats[i].vk))
         out[n++] = vk_format_to_pipe_format(tvk_formats[i].vk);
   }
   return n;
}

static VkFormatFeatureFlags2
tvk_storage_features(const struct tvk_format *f, bool image)
{
   unsigned s = f && (f->flags & TVK_FMT_TEX) ? tvk_format_storage(f->vk) : 0;
   if (!s)
      return 0;
   VkFormatFeatureFlags2 feat = image ? VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT
                                      : VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_BIT;
   if (s == 2)
      feat |= image ? VK_FORMAT_FEATURE_2_STORAGE_IMAGE_ATOMIC_BIT
                    : VK_FORMAT_FEATURE_2_STORAGE_TEXEL_BUFFER_ATOMIC_BIT;
   return feat;
}

/* Tipos de memoria con mosaico (además de los lineales) */
const uint8_t tvk_tiled_kinds[TVK_TILED_KIND_COUNT] = { 0x70, 0x74, 0x6c, 0x18, 0x40,
                                                         /* 4 muestras */ 0x78, 0x7c, 0x6e, 0x1a, 0x42 };

/* Tipo de memoria con 4 muestras (nv50_mt_choose_storage_type sin compresión) */
uint8_t
tvk_ms_kind(const struct tvk_format *f)
{
   switch (f->kind) {
   case 0x6c: return 0x6e;   /* Z16 */
   case 0x18: return 0x1a;   /* Z24S8 */
   case 0x40: return 0x42;   /* Z32F */
   case 0x74: return 0x74;   /* 128 bits: igual */
   default:
      return f->bpp == 4 ? 0x78 : f->bpp == 8 ? 0x7c : 0x70;
   }
}

static VkFormatFeatureFlags2
tvk_format_features(const struct tvk_format *f, bool linear)
{
   VkFormatFeatureFlags2 feat = 0;
   if (!f)
      return 0;
   if (f->flags & TVK_FMT_TEX) {
      feat |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_2_TRANSFER_SRC_BIT |
              VK_FORMAT_FEATURE_2_TRANSFER_DST_BIT;
      if (!(f->flags & (TVK_FMT_ZS | TVK_FMT_INT)))
         feat |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
   }
   if (!linear || !(f->flags & TVK_FMT_ZS)) {
      if (f->flags & TVK_FMT_RT)
         feat |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT;
      if (f->flags & TVK_FMT_BLEND)
         feat |= VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BLEND_BIT;
   }
   /* profundidad solo en mosaico; color lineal sí se puede dibujar (sin profundidad) */
   if ((f->flags & TVK_FMT_ZS) && !linear)
      feat |= VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT;
   if (((f->flags & (TVK_FMT_ZS | TVK_FMT_EMUL)) || f->blk) && linear)
      feat = 0;
   /* BlitImage (con shaders, vk_meta) en mosaico: origen si se puede muestrear, destino si se puede dibujar */
   if (!linear && (f->flags & TVK_FMT_TEX)) {
      if (f->flags & TVK_FMT_ZS)
         feat |= VK_FORMAT_FEATURE_2_BLIT_SRC_BIT | VK_FORMAT_FEATURE_2_BLIT_DST_BIT;
      else
         feat |= VK_FORMAT_FEATURE_2_BLIT_SRC_BIT |
                 ((f->flags & TVK_FMT_RT) ? VK_FORMAT_FEATURE_2_BLIT_DST_BIT : 0);
   }
   /* almacenamiento: solo en mosaico (la ranura g[] en modo lineal no tiene filas) */
   if (!linear)
      feat |= tvk_storage_features(f, true);
   return feat;
}

VKAPI_ATTR void VKAPI_CALL
tvk_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice physicalDevice, VkFormat format,
                                       VkFormatProperties2 *pFormatProperties)
{
   const struct tvk_format *f = tvk_format(format);
   VkFormatFeatureFlags2 lin = tvk_format_features(f, true);
   VkFormatFeatureFlags2 opt = tvk_format_features(f, false);
   VkFormatFeatureFlags2 buf = (f && (f->flags & TVK_FMT_VTX)) ?
                               VK_FORMAT_FEATURE_2_VERTEX_BUFFER_BIT : 0;
   if (f && (f->flags & TVK_FMT_TEX) && !(f->flags & (TVK_FMT_ZS | TVK_FMT_EMUL)) && !f->blk)
      buf |= VK_FORMAT_FEATURE_2_UNIFORM_TEXEL_BUFFER_BIT;
   buf |= tvk_storage_features(f, false);

   pFormatProperties->formatProperties = (VkFormatProperties) {
      .linearTilingFeatures = (VkFormatFeatureFlags)lin,
      .optimalTilingFeatures = (VkFormatFeatureFlags)opt,
      .bufferFeatures = (VkFormatFeatureFlags)buf,
   };
   vk_foreach_struct(stype, ext, pFormatProperties->pNext) {
      switch (stype) {
      case VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3: {
         VkFormatProperties3 *p3 = (void *)ext;
         p3->linearTilingFeatures = lin;
         p3->optimalTilingFeatures = opt;
         p3->bufferFeatures = buf;
         break;
      }
      default:
         vk_debug_ignored_stype(stype);
         break;
      }
   }
}

VKAPI_ATTR VkResult VKAPI_CALL
tvk_GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice physicalDevice,
                                            const VkPhysicalDeviceImageFormatInfo2 *pInfo,
                                            VkImageFormatProperties2 *pProps)
{
   const struct tvk_format *f = tvk_format(pInfo->format);
   bool linear = pInfo->tiling == VK_IMAGE_TILING_LINEAR;
   VkFormatFeatureFlags2 feat = tvk_format_features(f, linear);
   /* EXTENDED_USAGE: basta con que el uso lo tenga algún formato compatible (las vistas lo cubrirán) */
   if ((pInfo->flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) && !vk_format_is_depth_or_stencil(pInfo->format)) {
      const enum pipe_format pf = vk_format_to_pipe_format(pInfo->format);
      const bool comp = util_format_is_compressed(pf);
      for (unsigned i = 0; i < ARRAY_SIZE(tvk_formats); i++) {
         const enum pipe_format g = vk_format_to_pipe_format(tvk_formats[i].vk);
         if (vk_format_is_depth_or_stencil(tvk_formats[i].vk) || util_format_is_compressed(g) != comp)
            continue;
         if (comp ? util_format_linear(g) == util_format_linear(pf)
                  : util_format_get_blocksize(g) == util_format_get_blocksize(pf))
            feat |= tvk_format_features(&tvk_formats[i], linear);
      }
   }

   pProps->imageFormatProperties = (VkImageFormatProperties) { 0 };
   if (!feat || pInfo->tiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)
      return VK_ERROR_FORMAT_NOT_SUPPORTED;

   /* cada uso pedido tiene que estar cubierto */
   VkImageUsageFlags u = pInfo->usage;
   if ((u & VK_IMAGE_USAGE_SAMPLED_BIT) && !(feat & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if ((u & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && !(feat & VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if ((u & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
       !(feat & VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if ((u & VK_IMAGE_USAGE_STORAGE_BIT) && !(feat & VK_FORMAT_FEATURE_2_STORAGE_IMAGE_BIT))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if ((u & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) &&
       !(feat & (VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT)))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   /* lineal: solo 2D de un nivel (la pantalla y las copias); en mosaico 1D, 2D (y cubos) y 3D */
   if (linear && pInfo->type != VK_IMAGE_TYPE_2D)
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if ((pInfo->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) && (linear || pInfo->type != VK_IMAGE_TYPE_2D))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   if (pInfo->type == VK_IMAGE_TYPE_3D && (f->flags & TVK_FMT_ZS))
      return VK_ERROR_FORMAT_NOT_SUPPORTED;

   VkExtent3D ext = { 8192, 8192, 1 };
   if (pInfo->type == VK_IMAGE_TYPE_1D)
      ext.height = 1;
   else if (pInfo->type == VK_IMAGE_TYPE_3D)
      ext = (VkExtent3D) { 2048, 2048, 2048 };
   pProps->imageFormatProperties = (VkImageFormatProperties) {
      .maxExtent = ext,
      .maxMipLevels = linear ? 1 : util_logbase2(MAX3(ext.width, ext.height, ext.depth)) + 1,
      .maxArrayLayers = linear || pInfo->type == VK_IMAGE_TYPE_3D ? 1 : 512,
      .sampleCounts = VK_SAMPLE_COUNT_1_BIT,
      .maxResourceSize = UINT32_MAX,
   };
   /* 4 muestras: 2D en mosaico que se pueda dibujar (posiciones estándar de Vulkan; las de 2 y 8 no lo son) */
   if (!linear && pInfo->type == VK_IMAGE_TYPE_2D &&
       !(pInfo->flags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) &&
       (feat & (VK_FORMAT_FEATURE_2_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_2_DEPTH_STENCIL_ATTACHMENT_BIT)) &&
       !(u & VK_IMAGE_USAGE_STORAGE_BIT))
      pProps->imageFormatProperties.sampleCounts |= VK_SAMPLE_COUNT_4_BIT;
   vk_foreach_struct(stype, ext, pProps->pNext) {
      switch (stype) {
      case VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES: {
         VkExternalImageFormatProperties *e = (void *)ext;
         e->externalMemoryProperties = (VkExternalMemoryProperties) { 0 };
         break;
      }
      default:
         vk_debug_ignored_stype(stype);
         break;
      }
   }
   return VK_SUCCESS;
}
