/*
 * D3D9 sobre DXVK sobre tesla: borra de azul, pinta un triángulo rojo (función fija, XYZRHW|DIFFUSE) y lee el
 * back buffer con GetRenderTargetData. También un Present, para el swapchain.
 * SPDX-License-Identifier: MIT
 */
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>

#define L 64

struct vert { float x, y, z, rhw; DWORD c; };

static int malos;

static void
mira(const char *que, DWORD v, DWORD quiero)
{
   if (v != quiero) {
      printf("MAL: %s = %08lx, quería %08lx\n", que, (unsigned long)v, (unsigned long)quiero);
      malos++;
   }
}

int
main(void)
{
   WNDCLASSA wc = { 0 };
   wc.lpfnWndProc = DefWindowProcA;
   wc.hInstance = GetModuleHandleA(NULL);
   wc.lpszClassName = "tesla";
   RegisterClassA(&wc);
   HWND w = CreateWindowA("tesla", "tesla d3d9", WS_OVERLAPPEDWINDOW, 0, 0, L, L, NULL, NULL, wc.hInstance, NULL);
   ShowWindow(w, SW_SHOW);   /* oculta no tiene superficie (con el driver Wayland de Wine) */
   UpdateWindow(w);
   IDirect3D9 *d3d = Direct3DCreate9(D3D_SDK_VERSION);
   if (!d3d) {
      printf("MAL: Direct3DCreate9\nRESULTADO: 1 fallos\n");
      return 1;
   }
   D3DADAPTER_IDENTIFIER9 id;
   IDirect3D9_GetAdapterIdentifier(d3d, 0, 0, &id);
   printf("adaptador: %s (%s)\n", id.Description, id.Driver);

   D3DPRESENT_PARAMETERS pp = { 0 };
   pp.Windowed = TRUE;
   pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
   pp.BackBufferWidth = L;
   pp.BackBufferHeight = L;
   pp.BackBufferFormat = D3DFMT_A8R8G8B8;
   pp.hDeviceWindow = w;
   IDirect3DDevice9 *dev;
   HRESULT hr = IDirect3D9_CreateDevice(d3d, 0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
   if (FAILED(hr)) {
      printf("MAL: CreateDevice %08lx\nRESULTADO: 1 fallos\n", (unsigned long)hr);
      return 1;
   }
   IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
   IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
   IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff0000ff, 1.0f, 0);
   IDirect3DDevice9_BeginScene(dev);
   const struct vert v[3] = {
      { 0, 0, 0.5f, 1, 0xffff0000 }, { L, 0, 0.5f, 1, 0xffff0000 }, { 0, L, 0.5f, 1, 0xffff0000 },
   };
   IDirect3DDevice9_SetFVF(dev, D3DFVF_XYZRHW | D3DFVF_DIFFUSE);
   IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLELIST, 1, v, sizeof(v[0]));
   IDirect3DDevice9_EndScene(dev);

   IDirect3DSurface9 *bb, *cpu;
   IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
   IDirect3DDevice9_CreateOffscreenPlainSurface(dev, L, L, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &cpu, NULL);
   hr = IDirect3DDevice9_GetRenderTargetData(dev, bb, cpu);
   if (FAILED(hr)) {
      printf("MAL: GetRenderTargetData %08lx\n", (unsigned long)hr);
      malos++;
   } else {
      D3DLOCKED_RECT r;
      IDirect3DSurface9_LockRect(cpu, &r, NULL, D3DLOCK_READONLY);
      const DWORD *px = r.pBits;
      const int pitch = r.Pitch / 4;
      mira("(8,8) triángulo", px[8 * pitch + 8], 0xffff0000);
      mira("(56,56) fondo", px[56 * pitch + 56], 0xff0000ff);
      mira("(40,10) triángulo", px[10 * pitch + 40], 0xffff0000);
      mira("(10,60) fondo", px[60 * pitch + 60], 0xff0000ff);
      IDirect3DSurface9_UnlockRect(cpu);
   }
   for (int i = 0; i < 30; i++) {
      hr = IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
      if (FAILED(hr)) {
         printf("MAL: Present %08lx\n", (unsigned long)hr);
         malos++;
         break;
      }
   }
   IDirect3DSurface9_Release(cpu);
   IDirect3DSurface9_Release(bb);
   IDirect3DDevice9_Release(dev);
   IDirect3D9_Release(d3d);
   printf(malos ? "RESULTADO: %d fallos\n" : "RESULTADO: todo bien\n", malos);
   return malos ? 1 : 0;
}
