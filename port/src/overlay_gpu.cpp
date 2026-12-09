/*
 * The settings overlay (ImGui) drawn on a GPU device (gpu.h): its renderer for any graphics API the GS back end runs
 * on (Vulkan now; GL keeps ImGui's own OpenGL 3 renderer, overlay.cpp). One program (shaders/ui.*, HWP_UI), ImGui's
 * textures as RGBA8 device textures (created, updated and destroyed as ImGui asks: RendererHasTextures), the draw
 * lists' vertices expanded from their indices into a vertex ring, one draw per command with its clip rectangle.
 *
 * Window thread only, between the GS back end's picture and the swap. The device's state the GS back end relies on
 * is left as it finds it: the overlay binds only its own slot (U_UI) and vertex layout, and the GS back end sets its
 * program, target, viewport and state before each of its draws; the scissor is turned off again at the end.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "imgui.h"
extern "C" {
#include "gpu.h"
#include "gpu_programs.h"
}
#include "overlay_gpu.h"

static const GpuOps *sDev;
static GpuBuf sVb;
static size_t sVbAt;
static const size_t kVbBytes = 4u << 20; /* the vertex ring: far more than a frame of the overlay */
static uint8_t *sPack;                   /* a texture update's rows, packed */
static size_t sPackCap;
static HwUiP sParams;

static uint32_t bits(float f) {
    uint32_t b;
    memcpy(&b, &f, sizeof b);
    return b;
}

int OverlayGpu_Init(const GpuOps *dev) {
    sDev = dev;
    sVb = dev->bufCreate(kVbBytes, GPU_BUF_VERTEX);
    if (sVb == 0) {
        return 0;
    }
    dev->bindVertices(sVb, GPU_LAYOUT_UI);
    sVbAt = 0;
    ImGuiIO &io = ImGui::GetIO();
    io.BackendRendererName = "ttt_gpu";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures;
    return 1;
}

static void texture(ImTextureData *tex) {
    if (tex->Status == ImTextureStatus_WantCreate) {
        GpuTex t = sDev->texCreate(GPU_RGBA8, tex->Width, tex->Height, tex->GetPixels());
        if (t == 0) {
            tex->SetStatus(ImTextureStatus_Destroyed);
            return;
        }
        sDev->texSampling(t, GPU_LINEAR, GPU_CLAMP);
        tex->SetTexID((ImTextureID)t);
        tex->SetStatus(ImTextureStatus_OK);
    } else if (tex->Status == ImTextureStatus_WantUpdates) {
        GpuTex t = (GpuTex)tex->TexID;
        for (ImTextureRect &r : tex->Updates) {
            size_t row = (size_t)r.w * 4, need = row * r.h;
            if (need > sPackCap) {
                ImGui::MemFree(sPack);
                sPackCap = need;
                sPack = (uint8_t *)ImGui::MemAlloc(sPackCap);
            }
            for (int y = 0; y < r.h; y++) {
                memcpy(sPack + row * y, tex->GetPixelsAt(r.x, r.y + y), row);
            }
            sDev->texUpload(t, r.x, r.y, r.w, r.h, sPack);
        }
        tex->SetStatus(ImTextureStatus_OK);
    } else if (tex->Status == ImTextureStatus_WantDestroy) {
        if (tex->TexID != ImTextureID_Invalid) {
            sDev->texDestroy((GpuTex)tex->TexID);
        }
        tex->SetTexID(ImTextureID_Invalid);
        tex->SetStatus(ImTextureStatus_Destroyed);
    }
}

void OverlayGpu_Render(ImDrawData *dd, int fbw, int fbh, int clear) {
    static const GpuState kBlend = {1,
                                    GPU_EQ_ADD,
                                    GPU_F_SRC_ALPHA,
                                    GPU_F_ONE_MINUS_SRC_ALPHA,
                                    GPU_F_ONE,
                                    GPU_F_ONE_MINUS_SRC_ALPHA,
                                    0xF,
                                    0,
                                    GPU_Z_ALWAYS,
                                    0,
                                    GPU_LOGIC_OFF,
                                    0};
    const ImVec2 sc = dd->FramebufferScale, off = dd->DisplayPos;
    if (fbw <= 0 || fbh <= 0) {
        return;
    }
    if (dd->Textures != nullptr) {
        for (ImTextureData *t : *dd->Textures) {
            if (t->Status != ImTextureStatus_OK) {
                texture(t);
            }
        }
    }
    sDev->target(0, 0);
    sDev->viewport(0, 0, fbw, fbh);
    if (clear) { /* no picture of the game under the setup screen: a plain background */
        const uint32_t c[4] = {bits(0.07f), bits(0.07f), bits(0.09f), bits(1.0f)};
        sDev->scissor(0, 0, 0, 0, 0);
        sDev->clear(c);
    }
    sDev->program(HWP_UI);
    sParams.screen[0] = fbw;
    sParams.screen[1] = fbh;
    sParams.flip = sDev->limit(GPU_WINDOW_Y_UP);
    sDev->params(&sParams, sizeof sParams);
    sDev->state(&kBlend);
    for (const ImDrawList *dl : dd->CmdLists) {
        size_t n = 0;
        for (int k = 0; k < dl->CmdBuffer.Size; k++) {
            n += dl->CmdBuffer[k].UserCallback == nullptr ? dl->CmdBuffer[k].ElemCount : 0;
        }
        size_t bytes = n * sizeof(GpuUiVtx);
        if (n == 0 || bytes > kVbBytes) {
            continue;
        }
        int fresh = sVbAt + bytes > kVbBytes;
        if (fresh) {
            sVbAt = 0;
        }
        GpuUiVtx *o = (GpuUiVtx *)sDev->bufMap(sVb, sVbAt, bytes, fresh);
        uint32_t first = (uint32_t)(sVbAt / sizeof(GpuUiVtx)), at = 0;
        const ImDrawVert *v = dl->VtxBuffer.Data;
        for (int k = 0; k < dl->CmdBuffer.Size; k++) { /* the indices expanded: one vertex each */
            const ImDrawCmd *cmd = &dl->CmdBuffer[k];
            if (cmd->UserCallback != nullptr) {
                continue;
            }
            for (unsigned i = 0; i < cmd->ElemCount; i++) {
                const ImDrawVert *s = &v[cmd->VtxOffset + dl->IdxBuffer[cmd->IdxOffset + i]];
                GpuUiVtx *d = &o[at++];
                d->x = bits((s->pos.x - off.x) * sc.x);
                d->y = bits((s->pos.y - off.y) * sc.y);
                d->u = bits(s->uv.x);
                d->v = bits(s->uv.y);
                d->rgba = s->col; /* IM_COL32: R in the low byte, as RGBA8 */
            }
        }
        sDev->bufUnmap(sVb);
        sVbAt += bytes; /* (whole vertices: the next list's first is an index into the ring) */
        at = 0;
        for (int k = 0; k < dl->CmdBuffer.Size; k++) {
            const ImDrawCmd *cmd = &dl->CmdBuffer[k];
            if (cmd->UserCallback != nullptr) {
                if (cmd->UserCallback != ImGui::GetPlatformIO().DrawCallback_ResetRenderState) {
                    cmd->UserCallback(dl, cmd);
                }
                continue;
            }
            float x0 = (cmd->ClipRect.x - off.x) * sc.x, y0 = (cmd->ClipRect.y - off.y) * sc.y;
            float x1 = (cmd->ClipRect.z - off.x) * sc.x, y1 = (cmd->ClipRect.w - off.y) * sc.y;
            x0 = x0 < 0.0f ? 0.0f : x0;
            y0 = y0 < 0.0f ? 0.0f : y0;
            x1 = x1 > (float)fbw ? (float)fbw : x1;
            y1 = y1 > (float)fbh ? (float)fbh : y1;
            if (x1 > x0 && y1 > y0 && cmd->ElemCount > 0) {
                sDev->scissor(1, (int)x0, (int)y0, (int)(x1 - x0), (int)(y1 - y0));
                sDev->bindTex(U_UI, (GpuTex)cmd->GetTexID());
                sDev->draw(GPU_TRIANGLES, first + at, cmd->ElemCount);
            }
            at += cmd->ElemCount;
        }
    }
    sDev->scissor(0, 0, 0, 0, 0);
}

void OverlayGpu_Shutdown(void) {
    for (ImTextureData *t : ImGui::GetPlatformIO().Textures) {
        if (t->RefCount == 1 && t->TexID != ImTextureID_Invalid) {
            t->Status = ImTextureStatus_WantDestroy;
            texture(t);
        }
    }
    ImGui::MemFree(sPack);
    sPack = nullptr;
    sPackCap = 0;
    sDev = nullptr;
}
