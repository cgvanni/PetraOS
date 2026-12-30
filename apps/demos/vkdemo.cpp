/* vkdemo.cpp -- Native 3D Vulkan hardware rendering demo for PetraOS (Mesa RADV + ACO).
 *
 * Renders a lit 3D scene (rotating main cube, orbiting satellite cube, and perspective
 * floor plane) using hardware depth testing (D32_SFLOAT) and Blinn-Phong SPIR-V shaders
 * compiled on-the-fly by Mesa ACO for GFX10.3 (Radeon RX 6900 XT).
 *
 * Modes:
 *   vkdemo.exe                 -- interactive 800x600 Win32 window via VK_KHR_win32_surface
 *   vkdemo.exe --frames N      -- render N frames in window and exit cleanly
 *   vkdemo.exe --headless      -- offscreen 256x256 VRAM render + readback verification
 */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef PETRA_HAVE_VULKAN
int main(void)
{
    printf("vkdemo: built without Vulkan headers (third_party/mesa missing)\n");
    return 1;
}
#else

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include "vkdemo_shaders.h"

/* --------------------------------------------------- Math helpers */

struct Mat4 {
    float m[16];
}; /* column-major for GLSL */

static Mat4 mat4_ident(void)
{
    Mat4 r = {};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.0f;
    return r;
}

static Mat4 mat4_mul(const Mat4 &a, const Mat4 &b)
{
    Mat4 r = {};
    for (int c = 0; c < 4; c++) {
        for (int row = 0; row < 4; row++) {
            float s = 0.0f;
            for (int k = 0; k < 4; k++) {
                s += a.m[k * 4 + row] * b.m[c * 4 + k];
            }
            r.m[c * 4 + row] = s;
        }
    }
    return r;
}

static Mat4 mat4_translate(float x, float y, float z)
{
    Mat4 r = mat4_ident();
    r.m[12] = x;
    r.m[13] = y;
    r.m[14] = z;
    return r;
}

static Mat4 mat4_scale(float s)
{
    Mat4 r = {};
    r.m[0] = r.m[5] = r.m[10] = s;
    r.m[15] = 1.0f;
    return r;
}

static Mat4 mat4_rot_y(float a)
{
    Mat4 r = mat4_ident();
    float c = cosf(a), s = sinf(a);
    r.m[0] = c;
    r.m[8] = s;
    r.m[2] = -s;
    r.m[10] = c;
    return r;
}

static Mat4 mat4_rot_x(float a)
{
    Mat4 r = mat4_ident();
    float c = cosf(a), s = sinf(a);
    r.m[5] = c;
    r.m[9] = -s;
    r.m[6] = s;
    r.m[10] = c;
    return r;
}

static Mat4 mat4_perspective_vk(float fovy_rad, float aspect, float zn, float zf)
{
    float f = 1.0f / tanf(fovy_rad * 0.5f);
    Mat4 r = {};
    r.m[0] = f / aspect;
    r.m[5] = -f; /* Vulkan NDC Y points down */
    r.m[10] = zf / (zn - zf);
    r.m[11] = -1.0f;
    r.m[14] = (zn * zf) / (zn - zf);
    return r;
}

static Mat4 mat4_look_at(float ex, float ey, float ez, float cx, float cy, float cz)
{
    float fx = cx - ex, fy = cy - ey, fz = cz - ez;
    float fl = sqrtf(fx * fx + fy * fy + fz * fz);
    fx /= fl;
    fy /= fl;
    fz /= fl;
    float ux = 0.0f, uy = 1.0f, uz = 0.0f;
    /* s = normalize(cross(f, u)) */
    float sx = fy * uz - fz * uy;
    float sy = fz * ux - fx * uz;
    float sz = fx * uy - fy * ux;
    float sl = sqrtf(sx * sx + sy * sy + sz * sz);
    sx /= sl;
    sy /= sl;
    sz /= sl;
    /* u2 = cross(s, f) */
    float u2x = sy * fz - sz * fy;
    float u2y = sz * fx - sx * fz;
    float u2z = sx * fy - sy * fx;
    Mat4 r = mat4_ident();
    r.m[0] = sx;
    r.m[4] = sy;
    r.m[8] = sz;
    r.m[12] = -(sx * ex + sy * ey + sz * ez);
    r.m[1] = u2x;
    r.m[5] = u2y;
    r.m[9] = u2z;
    r.m[13] = -(u2x * ex + u2y * ey + u2z * ez);
    r.m[2] = -fx;
    r.m[6] = -fy;
    r.m[10] = -fz;
    r.m[14] = (fx * ex + fy * ey + fz * ez);
    return r;
}

struct PushData {
    Mat4 mvp;
    Mat4 model;
};

struct Vertex {
    float pos[3];
    float norm[3];
    float col[3];
};

/* 36 vertices for a unit cube [-0.8..+0.8] with 6 distinct face colors + outward normals. */
static void build_cube(Vertex *out, const float face_cols[6][3], float h)
{
    struct Face {
        float n[3];
        float p[4][3];
    };
    static const Face kFaces[6] = {
        {{0, 0, 1}, {{-1, -1, 1}, {1, -1, 1}, {1, 1, 1}, {-1, 1, 1}}},      /* +Z front */
        {{0, 0, -1}, {{1, -1, -1}, {-1, -1, -1}, {-1, 1, -1}, {1, 1, -1}}}, /* -Z back  */
        {{1, 0, 0}, {{1, -1, 1}, {1, -1, -1}, {1, 1, -1}, {1, 1, 1}}},      /* +X right */
        {{-1, 0, 0}, {{-1, -1, -1}, {-1, -1, 1}, {-1, 1, 1}, {-1, 1, -1}}}, /* -X left  */
        {{0, 1, 0}, {{-1, 1, 1}, {1, 1, 1}, {1, 1, -1}, {-1, 1, -1}}},      /* +Y top   */
        {{0, -1, 0}, {{-1, -1, -1}, {1, -1, -1}, {1, -1, 1}, {-1, -1, 1}}}, /* -Y bot   */
    };
    static const int kIdx[6] = {0, 1, 2, 0, 2, 3};
    int v = 0;
    for (int f = 0; f < 6; f++) {
        for (int i = 0; i < 6; i++) {
            const float *p = kFaces[f].p[kIdx[i]];
            out[v].pos[0] = p[0] * h;
            out[v].pos[1] = p[1] * h;
            out[v].pos[2] = p[2] * h;
            out[v].norm[0] = kFaces[f].n[0];
            out[v].norm[1] = kFaces[f].n[1];
            out[v].norm[2] = kFaces[f].n[2];
            out[v].col[0] = face_cols[f][0];
            out[v].col[1] = face_cols[f][1];
            out[v].col[2] = face_cols[f][2];
            v++;
        }
    }
}

/* 8x8 checkered 3D floor plane at y = -1.35 (64 quads = 384 vertices). */
static void build_floor(Vertex *out)
{
    int v = 0;
    const float y = -1.35f;
    const float tile = 0.75f;
    for (int gz = -4; gz < 4; gz++) {
        for (int gx = -4; gx < 4; gx++) {
            float x0 = gx * tile, x1 = (gx + 1) * tile;
            float z0 = gz * tile, z1 = (gz + 1) * tile;
            bool light = ((gx + gz) & 1) == 0;
            float c0 = light ? 0.24f : 0.11f;
            float c1 = light ? 0.28f : 0.13f;
            float c2 = light ? 0.35f : 0.17f;
            float q[4][3] = {{x0, y, z1}, {x1, y, z1}, {x1, y, z0}, {x0, y, z0}};
            static const int kIdx[6] = {0, 1, 2, 0, 2, 3};
            for (int i = 0; i < 6; i++) {
                out[v].pos[0] = q[kIdx[i]][0];
                out[v].pos[1] = q[kIdx[i]][1];
                out[v].pos[2] = q[kIdx[i]][2];
                out[v].norm[0] = 0.0f;
                out[v].norm[1] = 1.0f;
                out[v].norm[2] = 0.0f;
                out[v].col[0] = c0;
                out[v].col[1] = c1;
                out[v].col[2] = c2;
                v++;
            }
        }
    }
}

/* --------------------------------------------------- Vulkan dispatch */

#define VK_FN(name) PFN_##name name = nullptr;
struct VkFns {
    PFN_vkGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    VK_FN(vkCreateInstance)
    VK_FN(vkDestroyInstance)
    VK_FN(vkEnumeratePhysicalDevices)
    VK_FN(vkGetPhysicalDeviceProperties)
    VK_FN(vkGetPhysicalDeviceMemoryProperties)
    VK_FN(vkGetPhysicalDeviceQueueFamilyProperties)
    VK_FN(vkCreateDevice)
    VK_FN(vkDestroyDevice)
    VK_FN(vkGetDeviceQueue)
    VK_FN(vkQueueSubmit)
    VK_FN(vkQueueWaitIdle)
    VK_FN(vkDeviceWaitIdle)
    VK_FN(vkCreateWin32SurfaceKHR)
    VK_FN(vkDestroySurfaceKHR)
    VK_FN(vkGetPhysicalDeviceSurfaceSupportKHR)
    VK_FN(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)
    VK_FN(vkGetPhysicalDeviceSurfaceFormatsKHR)
    VK_FN(vkCreateSwapchainKHR)
    VK_FN(vkDestroySwapchainKHR)
    VK_FN(vkGetSwapchainImagesKHR)
    VK_FN(vkAcquireNextImageKHR)
    VK_FN(vkQueuePresentKHR)
    VK_FN(vkCreateBuffer)
    VK_FN(vkDestroyBuffer)
    VK_FN(vkGetBufferMemoryRequirements)
    VK_FN(vkBindBufferMemory)
    VK_FN(vkCreateImage)
    VK_FN(vkDestroyImage)
    VK_FN(vkGetImageMemoryRequirements)
    VK_FN(vkBindImageMemory)
    VK_FN(vkCreateImageView)
    VK_FN(vkDestroyImageView)
    VK_FN(vkAllocateMemory)
    VK_FN(vkFreeMemory)
    VK_FN(vkMapMemory)
    VK_FN(vkUnmapMemory)
    VK_FN(vkCreateShaderModule)
    VK_FN(vkDestroyShaderModule)
    VK_FN(vkCreateRenderPass)
    VK_FN(vkDestroyRenderPass)
    VK_FN(vkCreateFramebuffer)
    VK_FN(vkDestroyFramebuffer)
    VK_FN(vkCreatePipelineLayout)
    VK_FN(vkDestroyPipelineLayout)
    VK_FN(vkCreateGraphicsPipelines)
    VK_FN(vkDestroyPipeline)
    VK_FN(vkCreateCommandPool)
    VK_FN(vkDestroyCommandPool)
    VK_FN(vkAllocateCommandBuffers)
    VK_FN(vkResetCommandBuffer)
    VK_FN(vkBeginCommandBuffer)
    VK_FN(vkEndCommandBuffer)
    VK_FN(vkCmdBeginRenderPass)
    VK_FN(vkCmdEndRenderPass)
    VK_FN(vkCmdBindPipeline)
    VK_FN(vkCmdBindVertexBuffers)
    VK_FN(vkCmdPushConstants)
    VK_FN(vkCmdSetViewport)
    VK_FN(vkCmdSetScissor)
    VK_FN(vkCmdDraw)
    VK_FN(vkCmdCopyImageToBuffer)
    VK_FN(vkCmdPipelineBarrier)
    VK_FN(vkCreateFence)
    VK_FN(vkDestroyFence)
    VK_FN(vkWaitForFences)
    VK_FN(vkResetFences)
    VK_FN(vkCreateSemaphore)
    VK_FN(vkDestroySemaphore)
};
#undef VK_FN

static bool load_global_fns(VkFns &f, HMODULE dll)
{
    f.GetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)GetProcAddress(dll, "vk_icdGetInstanceProcAddr");
    if (!f.GetInstanceProcAddr) {
        f.GetInstanceProcAddr =
            (PFN_vkGetInstanceProcAddr)GetProcAddress(dll, "vkGetInstanceProcAddr");
    }

    if (!f.GetInstanceProcAddr) {
        return false;
    }

    f.vkCreateInstance =
        (PFN_vkCreateInstance)f.GetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    return f.vkCreateInstance != nullptr;
}

static bool load_instance_fns(VkFns &f, VkInstance inst)
{
#define LOAD(n)                                     \
    f.n = (PFN_##n)f.GetInstanceProcAddr(inst, #n); \
    if (!f.n) {                                     \
        printf("vkdemo: missing %s\n", #n);         \
        return false;                               \
    }
    LOAD(vkDestroyInstance);
    LOAD(vkEnumeratePhysicalDevices);
    LOAD(vkGetPhysicalDeviceProperties);
    LOAD(vkGetPhysicalDeviceMemoryProperties);
    LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD(vkCreateDevice);
    LOAD(vkDestroyDevice);
    LOAD(vkGetDeviceQueue);
    LOAD(vkQueueSubmit);
    LOAD(vkQueueWaitIdle);
    LOAD(vkDeviceWaitIdle);
    LOAD(vkCreateBuffer);
    LOAD(vkDestroyBuffer);
    LOAD(vkGetBufferMemoryRequirements);
    LOAD(vkBindBufferMemory);
    LOAD(vkCreateImage);
    LOAD(vkDestroyImage);
    LOAD(vkGetImageMemoryRequirements);
    LOAD(vkBindImageMemory);
    LOAD(vkCreateImageView);
    LOAD(vkDestroyImageView);
    LOAD(vkAllocateMemory);
    LOAD(vkFreeMemory);
    LOAD(vkMapMemory);
    LOAD(vkUnmapMemory);
    LOAD(vkCreateShaderModule);
    LOAD(vkDestroyShaderModule);
    LOAD(vkCreateRenderPass);
    LOAD(vkDestroyRenderPass);
    LOAD(vkCreateFramebuffer);
    LOAD(vkDestroyFramebuffer);
    LOAD(vkCreatePipelineLayout);
    LOAD(vkDestroyPipelineLayout);
    LOAD(vkCreateGraphicsPipelines);
    LOAD(vkDestroyPipeline);
    LOAD(vkCreateCommandPool);
    LOAD(vkDestroyCommandPool);
    LOAD(vkAllocateCommandBuffers);
    LOAD(vkResetCommandBuffer);
    LOAD(vkBeginCommandBuffer);
    LOAD(vkEndCommandBuffer);
    LOAD(vkCmdBeginRenderPass);
    LOAD(vkCmdEndRenderPass);
    LOAD(vkCmdBindPipeline);
    LOAD(vkCmdBindVertexBuffers);
    LOAD(vkCmdPushConstants);
    LOAD(vkCmdSetViewport);
    LOAD(vkCmdSetScissor);
    LOAD(vkCmdDraw);
    LOAD(vkCmdCopyImageToBuffer);
    LOAD(vkCmdPipelineBarrier);
    LOAD(vkCreateFence);
    LOAD(vkDestroyFence);
    LOAD(vkWaitForFences);
    LOAD(vkResetFences);
    LOAD(vkCreateSemaphore);
    LOAD(vkDestroySemaphore);
#undef LOAD
    f.vkCreateWin32SurfaceKHR =
        (PFN_vkCreateWin32SurfaceKHR)f.GetInstanceProcAddr(inst, "vkCreateWin32SurfaceKHR");
    f.vkDestroySurfaceKHR =
        (PFN_vkDestroySurfaceKHR)f.GetInstanceProcAddr(inst, "vkDestroySurfaceKHR");
    f.vkGetPhysicalDeviceSurfaceSupportKHR =
        (PFN_vkGetPhysicalDeviceSurfaceSupportKHR)f.GetInstanceProcAddr(
            inst, "vkGetPhysicalDeviceSurfaceSupportKHR");
    f.vkGetPhysicalDeviceSurfaceCapabilitiesKHR =
        (PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR)f.GetInstanceProcAddr(
            inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    f.vkGetPhysicalDeviceSurfaceFormatsKHR =
        (PFN_vkGetPhysicalDeviceSurfaceFormatsKHR)f.GetInstanceProcAddr(
            inst, "vkGetPhysicalDeviceSurfaceFormatsKHR");
    f.vkCreateSwapchainKHR =
        (PFN_vkCreateSwapchainKHR)f.GetInstanceProcAddr(inst, "vkCreateSwapchainKHR");
    f.vkDestroySwapchainKHR =
        (PFN_vkDestroySwapchainKHR)f.GetInstanceProcAddr(inst, "vkDestroySwapchainKHR");
    f.vkGetSwapchainImagesKHR =
        (PFN_vkGetSwapchainImagesKHR)f.GetInstanceProcAddr(inst, "vkGetSwapchainImagesKHR");
    f.vkAcquireNextImageKHR =
        (PFN_vkAcquireNextImageKHR)f.GetInstanceProcAddr(inst, "vkAcquireNextImageKHR");
    f.vkQueuePresentKHR = (PFN_vkQueuePresentKHR)f.GetInstanceProcAddr(inst, "vkQueuePresentKHR");
    return true;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties &mp, uint32_t bits,
                              VkMemoryPropertyFlags req)
{
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return UINT32_MAX;
}

static volatile bool g_quit = false;

static LRESULT CALLBACK vkdemo_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_CLOSE || msg == WM_DESTROY) {
        g_quit = true;

        if (msg == WM_DESTROY) {
            PostQuitMessage(0);
        }

        return 0;
    }

    if (msg == WM_ERASEBKGND) {
        return 1;
    }

    if (msg == WM_PAINT) {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    if (msg == WM_KEYDOWN && wp == VK_ESCAPE) {
        g_quit = true;
        return 0;
    }

    return DefWindowProcA(hwnd, msg, wp, lp);
}

static void record_scene(const VkFns &vk, VkCommandBuffer cmd, VkRenderPass rp, VkFramebuffer fb,
                         VkPipeline pipe, VkPipelineLayout layout, VkBuffer vbuf, uint32_t width,
                         uint32_t height, float angle)
{
    VkClearValue clears[2] = {};
    clears[0].color.float32[0] = 0.055f;
    clears[0].color.float32[1] = 0.075f;
    clears[0].color.float32[2] = 0.125f;
    clears[0].color.float32[3] = 1.0f;
    clears[1].depthStencil.depth = 1.0f;
    clears[1].depthStencil.stencil = 0;

    VkRenderPassBeginInfo rbi = {};
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = rp;
    rbi.framebuffer = fb;
    rbi.renderArea.extent.width = width;
    rbi.renderArea.extent.height = height;
    rbi.clearValueCount = 2;
    rbi.pClearValues = clears;

    vk.vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vk.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);

    VkViewport vp = {0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
    VkRect2D sc = {{0, 0}, {width, height}};
    vk.vkCmdSetViewport(cmd, 0, 1, &vp);
    vk.vkCmdSetScissor(cmd, 0, 1, &sc);

    VkDeviceSize off = 0;
    vk.vkCmdBindVertexBuffers(cmd, 0, 1, &vbuf, &off);

    Mat4 proj = mat4_perspective_vk(55.0f * 3.14159265f / 180.0f, (float)width / (float)height,
                                    0.1f, 40.0f);
    Mat4 view = mat4_look_at(0.0f, 1.2f, 4.2f, 0.0f, -0.15f, 0.0f);
    Mat4 vp_mat = mat4_mul(proj, view);

    /* 1. Checkered 3D floor (verts 72..455) */
    PushData pc;
    pc.model = mat4_rot_y(angle * 0.15f);
    pc.mvp = mat4_mul(vp_mat, pc.model);
    vk.vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
    vk.vkCmdDraw(cmd, 384, 1, 72, 0);

    /* 2. Main spinning lit cube (verts 0..35) */
    pc.model = mat4_mul(mat4_rot_y(angle), mat4_rot_x(angle * 0.63f));
    pc.mvp = mat4_mul(vp_mat, pc.model);
    vk.vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
    vk.vkCmdDraw(cmd, 36, 1, 0, 0);

    /* 3. Orbiting satellite cube (verts 36..71) -- tests real 3D depth occlusion */
    float ox = cosf(angle * 1.35f) * 1.95f;
    float oz = sinf(angle * 1.35f) * 1.95f;
    float oy = sinf(angle * 2.1f) * 0.35f;
    Mat4 sat = mat4_mul(
        mat4_translate(ox, oy, oz),
        mat4_mul(mat4_rot_y(-angle * 2.2f), mat4_mul(mat4_rot_x(angle * 1.4f), mat4_scale(0.42f))));
    pc.model = sat;
    pc.mvp = mat4_mul(vp_mat, pc.model);
    vk.vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(pc), &pc);
    vk.vkCmdDraw(cmd, 36, 1, 36, 0);

    vk.vkCmdEndRenderPass(cmd);
}

int main(int argc, char **argv)
{
    bool headless = false;
    bool still = false;
    int max_frames = 0;
    const char *dll_path = nullptr;
    const char *radv_debug = nullptr;
    const char *icd_path = nullptr;
    const char *dump_ppm = nullptr;
    bool loader_debug = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--headless")) {
            headless = true;
        } else if (!strcmp(argv[i], "--still")) {
            still = true;
        } else if (!strcmp(argv[i], "--loader-debug")) {
            loader_debug = true;
        } else if (!strcmp(argv[i], "--frames") && i + 1 < argc) {
            max_frames = atoi(argv[++i]);
        } else if (!strcmp(argv[i], "--dll") && i + 1 < argc) {
            dll_path = argv[++i];
        } else if (!strcmp(argv[i], "--icd") && i + 1 < argc) {
            icd_path = argv[++i];
        } else if (!strcmp(argv[i], "--radv-debug") && i + 1 < argc) {
            radv_debug = argv[++i];
        } else if (!strcmp(argv[i], "--dump") && i + 1 < argc) {
            dump_ppm = argv[++i];
        }
    }

    if (radv_debug) {
        SetEnvironmentVariableA("RADV_DEBUG", radv_debug);
        printf("vkdemo: RADV_DEBUG=%s\n", radv_debug);
    }

    if (icd_path) {
        SetEnvironmentVariableA("VK_ICD_FILENAMES", icd_path);
        printf("vkdemo: VK_ICD_FILENAMES=%s\n", icd_path);
    }

    if (loader_debug) {
        SetEnvironmentVariableA("VK_LOADER_DEBUG", "all");
        printf("vkdemo: VK_LOADER_DEBUG=all\n");
    }

    const char *candidates[] = {
        dll_path,
        "vulkan-1.dll",
        "C:\\PetraOS\\system\\vulkan-1.dll",
        "vulkan_radeon.dll",
        "C:\\PetraOS\\system\\vulkan_radeon.dll",
        "C:\\vulkan_radeon.dll",
    };
    HMODULE dll = nullptr;
    for (int i = 0; i < (int)(sizeof(candidates) / sizeof(candidates[0])); i++) {
        if (!candidates[i]) {
            continue;
        }

        dll = LoadLibraryA(candidates[i]);
        if (dll) {
            printf("vkdemo: loaded %s\n", candidates[i]);
            break;
        }
    }

    if (!dll) {
        printf("vkdemo: FAIL: could not load Vulkan DLL (err=%lu)\n", GetLastError());
        return 1;
    }

    VkFns vk;

    if (!load_global_fns(vk, dll)) {
        printf("vkdemo: FAIL: missing vk_icdGetInstanceProcAddr / vkCreateInstance\n");
        FreeLibrary(dll);
        return 1;
    }

    VkApplicationInfo app = {};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "PetraOS RADV 3D Demo";
    app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app.pEngineName = "PetraOS";
    app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app.apiVersion = VK_API_VERSION_1_2;

    const char *inst_exts[] = {
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
    };
    VkInstanceCreateInfo ici = {};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;

    if (!headless) {
        ici.enabledExtensionCount = 2;
        ici.ppEnabledExtensionNames = inst_exts;
    }

    VkInstance inst = VK_NULL_HANDLE;

    VkResult res = vk.vkCreateInstance(&ici, nullptr, &inst);
    if (res != VK_SUCCESS) {
        printf("vkdemo: FAIL: vkCreateInstance=%d\n", (int)res);
        FreeLibrary(dll);
        return 1;
    }

    if (!load_instance_fns(vk, inst)) {
        vk.vkDestroyInstance(inst, nullptr);
        FreeLibrary(dll);
        return 1;
    }

    uint32_t pd_count = 0;

    res = vk.vkEnumeratePhysicalDevices(inst, &pd_count, nullptr);
    if (res != VK_SUCCESS || pd_count == 0) {
        printf("vkdemo: FAIL: no Vulkan physical devices (res=%d, count=%u)\n", (int)res, pd_count);
        vk.vkDestroyInstance(inst, nullptr);
        FreeLibrary(dll);
        return 1;
    }

    VkPhysicalDevice pdevs[8] = {};

    if (pd_count > 8) {
        pd_count = 8;
    }

    vk.vkEnumeratePhysicalDevices(inst, &pd_count, pdevs);
    VkPhysicalDevice pdev = pdevs[0];
    VkPhysicalDeviceProperties props = {};
    for (uint32_t i = 0; i < pd_count; i++) {
        VkPhysicalDeviceProperties p = {};
        vk.vkGetPhysicalDeviceProperties(pdevs[i], &p);
        const char *dt = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) ? "DISCRETE_GPU"
                         : (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
                             ? "INTEGRATED_GPU"
                         : (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) ? "CPU"
                                                                         : "OTHER";
        printf("vkdemo: pdev[%u]: '%s' type=%s vendor=0x%04x device=0x%04x api=%u.%u.%u\n", i,
               p.deviceName, dt, p.vendorID, p.deviceID, VK_VERSION_MAJOR(p.apiVersion),
               VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion));

        if (i == 0 || (props.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
                       p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) {
            pdev = pdevs[i];
            props = p;
        }
    }
    const char *dev_type =
        (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)     ? "DISCRETE_GPU"
        : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) ? "INTEGRATED_GPU"
        : (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU)            ? "CPU"
                                                                       : "OTHER";
    printf("vkdemo: GPU='%s' type=%s vendor=0x%04x device=0x%04x api=%u.%u.%u\n", props.deviceName,
           dev_type, props.vendorID, props.deviceID, VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

    VkPhysicalDeviceMemoryProperties mem_props = {};
    vk.vkGetPhysicalDeviceMemoryProperties(pdev, &mem_props);
    for (uint32_t i = 0; i < mem_props.memoryHeapCount; i++) {
        printf("vkdemo: heap[%u] = %llu MB (flags=0x%x)\n", i,
               (unsigned long long)(mem_props.memoryHeaps[i].size >> 20),
               mem_props.memoryHeaps[i].flags);
    }

    uint32_t qf_count = 0;
    vk.vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, nullptr);
    VkQueueFamilyProperties qfs[8] = {};

    if (qf_count > 8) {
        qf_count = 8;
    }

    vk.vkGetPhysicalDeviceQueueFamilyProperties(pdev, &qf_count, qfs);
    uint32_t gfx_qf = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; i++) {
        if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            gfx_qf = i;
            break;
        }
    }

    if (gfx_qf == UINT32_MAX) {
        printf("vkdemo: FAIL: no graphics queue family\n");
        vk.vkDestroyInstance(inst, nullptr);
        FreeLibrary(dll);
        return 1;
    }

    HWND hwnd = nullptr;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    uint32_t width = headless ? 256u : 800u;
    uint32_t height = headless ? 256u : 600u;

    if (!headless) {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = vkdemo_wndproc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.lpszClassName = "PetraVkDemoClass";
        RegisterClassA(&wc);
        RECT rc = {0, 0, (LONG)width, (LONG)height};
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        char title[192];
        snprintf(title, sizeof(title), "PetraOS RADV 3D -- %s", props.deviceName);

        hwnd = CreateWindowA("PetraVkDemoClass", title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, 80, 60,
                             rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, wc.hInstance,
                             nullptr);
        if (!hwnd) {
            printf("vkdemo: FAIL: CreateWindowA failed\n");
            vk.vkDestroyInstance(inst, nullptr);
            FreeLibrary(dll);
            return 1;
        }

        VkWin32SurfaceCreateInfoKHR sci = {};
        sci.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR;
        sci.hinstance = wc.hInstance;
        sci.hwnd = hwnd;

        res = vk.vkCreateWin32SurfaceKHR(inst, &sci, nullptr, &surface);
        if (res != VK_SUCCESS) {
            printf("vkdemo: FAIL: vkCreateWin32SurfaceKHR=%d\n", (int)res);
            DestroyWindow(hwnd);
            vk.vkDestroyInstance(inst, nullptr);
            FreeLibrary(dll);
            return 1;
        }

        VkBool32 sup = VK_FALSE;
        vk.vkGetPhysicalDeviceSurfaceSupportKHR(pdev, gfx_qf, surface, &sup);
        printf("vkdemo: Win32 surface ready (present_supported=%u)\n", sup);
    }

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = {};
    dqci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    dqci.queueFamilyIndex = gfx_qf;
    dqci.queueCount = 1;
    dqci.pQueuePriorities = &q_prio;

    const char *dev_exts[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo dci = {};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &dqci;

    if (!headless) {
        dci.enabledExtensionCount = 1;
        dci.ppEnabledExtensionNames = dev_exts;
    }

    VkDevice dev = VK_NULL_HANDLE;

    res = vk.vkCreateDevice(pdev, &dci, nullptr, &dev);
    if (res != VK_SUCCESS) {
        printf("vkdemo: FAIL: vkCreateDevice=%d\n", (int)res);

        if (surface) {
            vk.vkDestroySurfaceKHR(inst, surface, nullptr);
        }

        if (hwnd) {
            DestroyWindow(hwnd);
        }

        vk.vkDestroyInstance(inst, nullptr);
        FreeLibrary(dll);
        return 1;
    }

    VkQueue queue = VK_NULL_HANDLE;
    vk.vkGetDeviceQueue(dev, gfx_qf, 0, &queue);
    printf("vkdemo: VkDevice + GFX queue created\n");

    /* Color format & targets (either swapchain or headless offscreen image) */
    VkFormat color_fmt = VK_FORMAT_B8G8R8A8_UNORM;
    VkFormat depth_fmt = VK_FORMAT_D32_SFLOAT;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkImage color_imgs[4] = {};
    VkImageView color_views[4] = {};
    VkDeviceMemory offscreen_mem = VK_NULL_HANDLE;
    uint32_t img_count = 1;

    if (!headless) {
        VkSurfaceCapabilitiesKHR caps = {};
        vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(pdev, surface, &caps);

        if (caps.currentExtent.width && caps.currentExtent.height) {
            width = caps.currentExtent.width;
            height = caps.currentExtent.height;
        }

        VkSwapchainCreateInfoKHR swci = {};
        swci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        swci.surface = surface;
        swci.minImageCount = (caps.minImageCount > 2) ? caps.minImageCount : 2;
        swci.imageFormat = color_fmt;
        swci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        swci.imageExtent.width = width;
        swci.imageExtent.height = height;
        swci.imageArrayLayers = 1;
        swci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        swci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        swci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        swci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        swci.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        swci.clipped = VK_TRUE;

        res = vk.vkCreateSwapchainKHR(dev, &swci, nullptr, &swapchain);
        if (res != VK_SUCCESS) {
            printf("vkdemo: FAIL: vkCreateSwapchainKHR=%d\n", (int)res);
            return 1;
        }

        img_count = 4;
        vk.vkGetSwapchainImagesKHR(dev, swapchain, &img_count, color_imgs);
        printf("vkdemo: swapchain %ux%u (%u images)\n", width, height, img_count);
    } else {
        VkImageCreateInfo ici_c = {};
        ici_c.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici_c.imageType = VK_IMAGE_TYPE_2D;
        ici_c.format = color_fmt;
        ici_c.extent = {width, height, 1};
        ici_c.mipLevels = 1;
        ici_c.arrayLayers = 1;
        ici_c.samples = VK_SAMPLE_COUNT_1_BIT;
        ici_c.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici_c.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        ici_c.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        res = vk.vkCreateImage(dev, &ici_c, nullptr, &color_imgs[0]);
        if (res != VK_SUCCESS) {
            printf("vkdemo: FAIL: create color image=%d\n", (int)res);
            return 1;
        }

        VkMemoryRequirements mr = {};
        vk.vkGetImageMemoryRequirements(dev, color_imgs[0], &mr);
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex =
            find_mem_type(mem_props, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

        res = vk.vkAllocateMemory(dev, &mai, nullptr, &offscreen_mem);
        if (res != VK_SUCCESS) {
            printf("vkdemo: FAIL: alloc color mem=%d\n", (int)res);
            return 1;
        }

        vk.vkBindImageMemory(dev, color_imgs[0], offscreen_mem, 0);
    }

    for (uint32_t i = 0; i < img_count; i++) {
        VkImageViewCreateInfo ivci = {};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = color_imgs[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = color_fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk.vkCreateImageView(dev, &ivci, nullptr, &color_views[i]);
    }

    /* Hardware D32_SFLOAT depth buffer in VRAM */
    VkImage depth_img = VK_NULL_HANDLE;
    VkDeviceMemory depth_mem = VK_NULL_HANDLE;
    VkImageView depth_view = VK_NULL_HANDLE;
    {
        VkImageCreateInfo dici = {};
        dici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        dici.imageType = VK_IMAGE_TYPE_2D;
        dici.format = depth_fmt;
        dici.extent = {width, height, 1};
        dici.mipLevels = 1;
        dici.arrayLayers = 1;
        dici.samples = VK_SAMPLE_COUNT_1_BIT;
        dici.tiling = VK_IMAGE_TILING_OPTIMAL;
        dici.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        dici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vk.vkCreateImage(dev, &dici, nullptr, &depth_img);
        VkMemoryRequirements mr = {};
        vk.vkGetImageMemoryRequirements(dev, depth_img, &mr);
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex =
            find_mem_type(mem_props, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vk.vkAllocateMemory(dev, &mai, nullptr, &depth_mem);
        vk.vkBindImageMemory(dev, depth_img, depth_mem, 0);
        VkImageViewCreateInfo ivci = {};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = depth_img;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = depth_fmt;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        vk.vkCreateImageView(dev, &ivci, nullptr, &depth_view);
    }

    /* Render pass (color + depth) */
    VkAttachmentDescription atts[2] = {};
    atts[0].format = color_fmt;
    atts[0].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[0].finalLayout =
        headless ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    atts[1].format = depth_fmt;
    atts[1].samples = VK_SAMPLE_COUNT_1_BIT;
    atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    atts[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depth_ref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &color_ref;
    subpass.pDepthStencilAttachment = &depth_ref;

    VkSubpassDependency deps[2] = {};
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].srcAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    deps[0].dstAccessMask =
        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;

    VkRenderPassCreateInfo rpci = {};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 2;
    rpci.pAttachments = atts;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;
    rpci.dependencyCount = headless ? 2u : 1u;
    rpci.pDependencies = deps;
    VkRenderPass rp = VK_NULL_HANDLE;
    vk.vkCreateRenderPass(dev, &rpci, nullptr, &rp);

    VkFramebuffer fbs[4] = {};
    for (uint32_t i = 0; i < img_count; i++) {
        VkImageView views[2] = {color_views[i], depth_view};
        VkFramebufferCreateInfo fbci = {};
        fbci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbci.renderPass = rp;
        fbci.attachmentCount = 2;
        fbci.pAttachments = views;
        fbci.width = width;
        fbci.height = height;
        fbci.layers = 1;
        vk.vkCreateFramebuffer(dev, &fbci, nullptr, &fbs[i]);
    }

    /* SPIR-V shader modules (ACO compiles these to GFX10.3 machine code inside
     * CreateGraphicsPipelines!) */
    VkShaderModuleCreateInfo vs_ci = {};
    vs_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    vs_ci.codeSize = sizeof(k_vkdemo_vert_spv);
    vs_ci.pCode = k_vkdemo_vert_spv;
    VkShaderModule vs_mod = VK_NULL_HANDLE;
    vk.vkCreateShaderModule(dev, &vs_ci, nullptr, &vs_mod);

    VkShaderModuleCreateInfo fs_ci = {};
    fs_ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    fs_ci.codeSize = sizeof(k_vkdemo_frag_spv);
    fs_ci.pCode = k_vkdemo_frag_spv;
    VkShaderModule fs_mod = VK_NULL_HANDLE;
    vk.vkCreateShaderModule(dev, &fs_ci, nullptr, &fs_mod);

    VkPushConstantRange pcr = {VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(PushData)};
    VkPipelineLayoutCreateInfo plci = {};
    plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    vk.vkCreatePipelineLayout(dev, &plci, nullptr, &pipe_layout);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_mod;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vbind = {0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription vattrs[3] = {
        {0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0},
        {1, 0, VK_FORMAT_R32G32B32_SFLOAT, 12},
        {2, 0, VK_FORMAT_R32G32B32_SFLOAT, 24},
    };
    VkPipelineVertexInputStateCreateInfo vi = {};
    vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vbind;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = vattrs;

    VkPipelineInputAssemblyStateCreateInfo ia = {};
    ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vps = {};
    vps.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    vps.viewportCount = 1;
    vps.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rast = {};
    rast.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rast.polygonMode = VK_POLYGON_MODE_FILL;
    rast.cullMode = VK_CULL_MODE_BACK_BIT;
    rast.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rast.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = {};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds = {};
    ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    ds.depthTestEnable = VK_TRUE;
    ds.depthWriteEnable = VK_TRUE;
    ds.depthCompareOp = VK_COMPARE_OP_LESS;

    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn = {};
    dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo gpci = {};
    gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    gpci.stageCount = 2;
    gpci.pStages = stages;
    gpci.pVertexInputState = &vi;
    gpci.pInputAssemblyState = &ia;
    gpci.pViewportState = &vps;
    gpci.pRasterizationState = &rast;
    gpci.pMultisampleState = &ms;
    gpci.pDepthStencilState = &ds;
    gpci.pColorBlendState = &cb;
    gpci.pDynamicState = &dyn;
    gpci.layout = pipe_layout;
    gpci.renderPass = rp;

    VkPipeline pipe = VK_NULL_HANDLE;

    res = vk.vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, nullptr, &pipe);
    if (res != VK_SUCCESS) {
        printf("vkdemo: FAIL: vkCreateGraphicsPipelines=%d\n", (int)res);
        return 1;
    }

    printf("vkdemo: ACO compiled GFX10.3 VS+FS pipeline OK\n");

    /* Vertex buffer: main cube (36) + satellite cube (36) + 8x8 floor (384) = 456 verts */
    const uint32_t total_verts = 36 + 36 + 384;
    const VkDeviceSize vb_size = total_verts * sizeof(Vertex);
    VkBuffer vbuf = VK_NULL_HANDLE;
    VkDeviceMemory vmem = VK_NULL_HANDLE;
    {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = vb_size;
        bci.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        vk.vkCreateBuffer(dev, &bci, nullptr, &vbuf);
        VkMemoryRequirements mr = {};
        vk.vkGetBufferMemoryRequirements(dev, vbuf, &mr);
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(mem_props, mr.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vk.vkAllocateMemory(dev, &mai, nullptr, &vmem);
        vk.vkBindBufferMemory(dev, vbuf, vmem, 0);

        Vertex *vptr = nullptr;
        vk.vkMapMemory(dev, vmem, 0, vb_size, 0, (void **)&vptr);
        static const float kMainCols[6][3] = {
            {0.92f, 0.24f, 0.28f}, /* +Z crimson */
            {0.16f, 0.78f, 0.48f}, /* -Z emerald */
            {0.22f, 0.56f, 0.96f}, /* +X cobalt  */
            {0.96f, 0.72f, 0.16f}, /* -X amber   */
            {0.72f, 0.34f, 0.94f}, /* +Y violet  */
            {0.14f, 0.80f, 0.86f}, /* -Y teal    */
        };
        static const float kSatCols[6][3] = {
            {0.98f, 0.82f, 0.26f}, {0.94f, 0.64f, 0.18f}, {0.98f, 0.74f, 0.22f},
            {0.88f, 0.58f, 0.14f}, {1.00f, 0.90f, 0.42f}, {0.76f, 0.48f, 0.12f},
        };
        build_cube(vptr + 0, kMainCols, 0.82f);
        build_cube(vptr + 36, kSatCols, 0.82f);
        build_floor(vptr + 72);
        vk.vkUnmapMemory(dev, vmem);
    }

    VkCommandPoolCreateInfo cpci = {};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = gfx_qf;
    VkCommandPool pool = VK_NULL_HANDLE;
    vk.vkCreateCommandPool(dev, &cpci, nullptr, &pool);

    VkCommandBufferAllocateInfo cbai = {};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vk.vkAllocateCommandBuffers(dev, &cbai, &cmd);

    VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    vk.vkCreateFence(dev, &fci, nullptr, &fence);

    int exit_code = 0;

    if (headless) {
        VkDeviceSize rb_size = (VkDeviceSize)width * height * 4;
        VkBuffer rb_buf = VK_NULL_HANDLE;
        VkDeviceMemory rb_mem = VK_NULL_HANDLE;
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = rb_size;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vk.vkCreateBuffer(dev, &bci, nullptr, &rb_buf);
        VkMemoryRequirements mr = {};
        vk.vkGetBufferMemoryRequirements(dev, rb_buf, &mr);
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = find_mem_type(mem_props, mr.memoryTypeBits,
                                            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vk.vkAllocateMemory(dev, &mai, nullptr, &rb_mem);
        vk.vkBindBufferMemory(dev, rb_buf, rb_mem, 0);

        VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vk.vkBeginCommandBuffer(cmd, &cbi);
        record_scene(vk, cmd, rp, fbs[0], pipe, pipe_layout, vbuf, width, height, 0.65f);
        VkBufferImageCopy region = {};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {width, height, 1};
        vk.vkCmdCopyImageToBuffer(cmd, color_imgs[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb_buf,
                                  1, &region);
        VkBufferMemoryBarrier rb_bar = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        rb_bar.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        rb_bar.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        rb_bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rb_bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        rb_bar.buffer = rb_buf;
        rb_bar.offset = 0;
        rb_bar.size = VK_WHOLE_SIZE;
        vk.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                                0, nullptr, 1, &rb_bar, 0, nullptr);
        vk.vkEndCommandBuffer(cmd);

        VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;

        res = vk.vkQueueSubmit(queue, 1, &si, fence);
        if (res != VK_SUCCESS) {
            printf("vkdemo: FAIL: vkQueueSubmit=%d\n", (int)res);
            exit_code = 1;
        } else {
            res = vk.vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
            if (res != VK_SUCCESS) {
                printf("vkdemo: FAIL: vkWaitForFences=%d\n", (int)res);
                exit_code = 1;
            } else {
                uint32_t *px = nullptr;
                vk.vkMapMemory(dev, rb_mem, 0, rb_size, 0, (void **)&px);
                uint32_t corner = px[0];
                uint32_t center = px[(height / 2) * width + (width / 2)];
                uint32_t non_bg = 0;
                uint32_t samples[8] = {};
                uint32_t sample_idx[8] = {};
                for (uint32_t i = 0; i < width * height; i++) {
                    if (px[i] != corner) {
                        if (non_bg < 8) {
                            samples[non_bg] = px[i];
                            sample_idx[non_bg] = i;
                        }

                        non_bg++;
                    }
                }

                if (dump_ppm) {
                    FILE *fp = fopen(dump_ppm, "wb");
                    if (fp) {
                        fprintf(fp, "P6\n%u %u\n255\n", width, height);
                        for (uint32_t i = 0; i < width * height; i++) {
                            uint32_t c = px[i];
                            uint8_t rgb[3] = {(uint8_t)((c >> 16) & 0xFFu),
                                              (uint8_t)((c >> 8) & 0xFFu), (uint8_t)(c & 0xFFu)};
                            fwrite(rgb, 1, 3, fp);
                        }
                        fclose(fp);
                        printf("vkdemo: saved %s (%ux%u)\n", dump_ppm, width, height);
                    }
                }

                vk.vkUnmapMemory(dev, rb_mem);
                printf(
                    "vkdemo: headless render complete: corner=0x%08x center=0x%08x non_bg=%u/%u\n",
                    corner, center, non_bg, width * height);

                if (non_bg > 0) {
                    printf("vkdemo: non_bg samples:");
                    for (uint32_t s = 0; s < non_bg && s < 8; s++) {
                        printf(" [%u,%u]=0x%08x", sample_idx[s] % width, sample_idx[s] / width,
                               samples[s]);
                    }
                    printf("\n");
                }

                bool is_sim = (strstr(props.deviceName, "PetraOS Sim") != nullptr);
                bool fault_ok = true;
                bool is_nv = (props.vendorID == 0x10DEu);

                HMODULE gpudll = LoadLibraryA(is_nv ? "petranv.dll" : "petragpu.dll");
                if (gpudll) {
                    typedef uint64_t (*PFN_QF)(uint64_t, void *, uint64_t);

                    PFN_QF qf = (PFN_QF)GetProcAddress(gpudll, is_nv ? "PetraNvQueryFault"
                                                                     : "PetraGpuQueryFault");
                    if (qf) {
                        struct {
                            uint64_t fault_addr;
                            uint32_t status;
                            uint32_t vmid;
                            uint64_t extra[2];
                        } flt = {};
                        bool queried = false;
                        for (uint64_t h = 1; h <= 8; h++) {
                            if (qf(h, &flt, 1)) {
                                queried = true;
                                break;
                            }
                        }

                        if (!queried) {
                            printf(
                                "vkdemo: GPU VM_FAULT query failed (no active context handle)\n");

                            if (!is_sim) {
                                fault_ok = false;
                            }
                        } else if (flt.status) {
                            printf("vkdemo: GPU VM_FAULT status=0x%08x vmid=%u addr=0x%012llx\n",
                                   flt.status, flt.vmid, (unsigned long long)flt.fault_addr);
                            fault_ok = false;
                        } else {
                            printf("vkdemo: GPU VM_FAULT=0 (clean)\n");
                        }
                    }

                    FreeLibrary(gpudll);
                }

                if (!is_sim) {
                    /* Expected BGRA8 clear color for {0.055, 0.075, 0.125, 1.0} is 0xFF0E1320. */
                    int cb = (int)(corner & 0xFFu), cg = (int)((corner >> 8) & 0xFFu);
                    int cr = (int)((corner >> 16) & 0xFFu), ca = (int)((corner >> 24) & 0xFFu);

                    bool corner_ok = (abs(cb - 0x20) <= 1 && abs(cg - 0x13) <= 1 &&
                                      abs(cr - 0x0E) <= 1 && abs(ca - 0xFF) <= 1);
                    if (!corner_ok || center == corner || non_bg < 1000u || !fault_ok) {
                        printf("vkdemo: FAIL: live hardware render verification failed "
                               "(corner_ok=%d center_diff=%d non_bg=%u fault_ok=%d)\n",
                               (int)corner_ok, (int)(center != corner), non_bg, (int)fault_ok);
                        exit_code = 1;
                    } else {
                        printf("vkdemo: LIVE HARDWARE 3D VERIFICATION PASS\n");
                    }
                }
            }
        }

        vk.vkDestroyBuffer(dev, rb_buf, nullptr);
        vk.vkFreeMemory(dev, rb_mem, nullptr);
    } else {
        VkSemaphoreCreateInfo smci = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        VkSemaphore img_avail = VK_NULL_HANDLE, render_done = VK_NULL_HANDLE;
        vk.vkCreateSemaphore(dev, &smci, nullptr, &img_avail);
        vk.vkCreateSemaphore(dev, &smci, nullptr, &render_done);

        DWORD t_start = GetTickCount();
        DWORD t_fps = t_start;
        int fps_frames = 0;
        int total_frames = 0;

        while (!g_quit) {
            MSG msg;
            while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    g_quit = true;
                    break;
                }

                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }

            if (g_quit) {
                break;
            }

            uint32_t idx = 0;

            res = vk.vkAcquireNextImageKHR(dev, swapchain, 5000000000ull, img_avail, VK_NULL_HANDLE,
                                           &idx);
            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
                printf("vkdemo: vkAcquireNextImageKHR=%d\n", (int)res);
                exit_code = 1;
                break;
            }

            float elapsed = still ? 0.0f : (float)(GetTickCount() - t_start) * 0.001f;
            float angle = 0.65f + elapsed * 0.85f;

            vk.vkResetCommandBuffer(cmd, 0);
            VkCommandBufferBeginInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            vk.vkBeginCommandBuffer(cmd, &cbi);
            record_scene(vk, cmd, rp, fbs[idx], pipe, pipe_layout, vbuf, width, height, angle);
            vk.vkEndCommandBuffer(cmd);

            VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &img_avail;
            si.pWaitDstStageMask = &wait_stage;
            si.commandBufferCount = 1;
            si.pCommandBuffers = &cmd;
            si.signalSemaphoreCount = 1;
            si.pSignalSemaphores = &render_done;

            vk.vkResetFences(dev, 1, &fence);

            res = vk.vkQueueSubmit(queue, 1, &si, fence);
            if (res != VK_SUCCESS) {
                printf("vkdemo: FAIL: vkQueueSubmit=%d\n", (int)res);
                exit_code = 1;
                break;
            }

            res = vk.vkWaitForFences(dev, 1, &fence, VK_TRUE, 5000000000ull);
            if (res != VK_SUCCESS) {
                printf("vkdemo: FAIL: vkWaitForFences=%d\n", (int)res);
                exit_code = 1;
                break;
            }

            VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
            pi.waitSemaphoreCount = 1;
            pi.pWaitSemaphores = &render_done;
            pi.swapchainCount = 1;
            pi.pSwapchains = &swapchain;
            pi.pImageIndices = &idx;

            res = vk.vkQueuePresentKHR(queue, &pi);
            if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
                printf("vkdemo: vkQueuePresentKHR=%d\n", (int)res);
                exit_code = 1;
                break;
            }

            fps_frames++;
            total_frames++;

            DWORD now = GetTickCount();
            if (now - t_fps >= 1000) {
                float fps = (float)fps_frames * 1000.0f / (float)(now - t_fps);
                char title[192];
                snprintf(title, sizeof(title), "PetraOS Vulkan 3D -- %s (%.1f FPS)",
                         props.deviceName, fps);
                SetWindowTextA(hwnd, title);
                fps_frames = 0;
                t_fps = now;
            }

            if (max_frames > 0 && total_frames >= max_frames) {
                break;
            }
        }

        vk.vkDeviceWaitIdle(dev);
        vk.vkDestroySemaphore(dev, render_done, nullptr);
        vk.vkDestroySemaphore(dev, img_avail, nullptr);
        DWORD total_ms = GetTickCount() - t_start;
        float avg_fps = (total_ms > 0) ? ((float)total_frames * 1000.0f / (float)total_ms) : 0.0f;
        printf("vkdemo: rendered %d hardware 3D frames (%.1f FPS, %lu ms)\n", total_frames, avg_fps,
               (unsigned long)total_ms);
    }

    vk.vkDeviceWaitIdle(dev);
    vk.vkDestroyFence(dev, fence, nullptr);
    vk.vkDestroyCommandPool(dev, pool, nullptr);
    vk.vkDestroyBuffer(dev, vbuf, nullptr);
    vk.vkFreeMemory(dev, vmem, nullptr);
    vk.vkDestroyPipeline(dev, pipe, nullptr);
    vk.vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
    vk.vkDestroyShaderModule(dev, fs_mod, nullptr);
    vk.vkDestroyShaderModule(dev, vs_mod, nullptr);
    for (uint32_t i = 0; i < img_count; i++) {
        vk.vkDestroyFramebuffer(dev, fbs[i], nullptr);
        vk.vkDestroyImageView(dev, color_views[i], nullptr);
    }
    vk.vkDestroyRenderPass(dev, rp, nullptr);
    vk.vkDestroyImageView(dev, depth_view, nullptr);
    vk.vkDestroyImage(dev, depth_img, nullptr);
    vk.vkFreeMemory(dev, depth_mem, nullptr);

    if (swapchain) {
        vk.vkDestroySwapchainKHR(dev, swapchain, nullptr);
    }

    if (headless) {
        vk.vkDestroyImage(dev, color_imgs[0], nullptr);
        vk.vkFreeMemory(dev, offscreen_mem, nullptr);
    }

    vk.vkDestroyDevice(dev, nullptr);

    if (surface) {
        vk.vkDestroySurfaceKHR(inst, surface, nullptr);
    }

    if (hwnd) {
        DestroyWindow(hwnd);
    }

    vk.vkDestroyInstance(inst, nullptr);
    FreeLibrary(dll);
    return exit_code;
}
#endif /* PETRA_HAVE_VULKAN */
