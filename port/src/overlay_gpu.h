/* The settings overlay's renderer on a GPU device (overlay_gpu.cpp), for overlay.cpp. C++ only (ImGui types). */
#ifndef PORT_OVERLAY_GPU_H
#define PORT_OVERLAY_GPU_H

struct ImDrawData;
struct GpuOps;

int OverlayGpu_Init(const struct GpuOps *dev);                       /* after ImGui's context: 1 when ready */
void OverlayGpu_Render(ImDrawData *dd, int fbw, int fbh, int clear); /* into the window; clear: a plain background */
void OverlayGpu_Shutdown(void);                                      /* its textures, before the context goes */

#endif
