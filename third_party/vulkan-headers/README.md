# Vulkan-Headers (C headers only)

From https://github.com/KhronosGroup/Vulkan-Headers, commit 69adb3b (VK_HEADER_VERSION 370, Vulkan 1.4.370):
`include/vulkan/vulkan_core.h`, `include/vulkan/vk_platform.h` and `include/vk_video/*.h` (which `vulkan_core.h`
includes). Licence: Apache-2.0 OR MIT (`LICENSE.md`). Unmodified.

The port includes `vulkan_core.h` with `VK_NO_PROTOTYPES` and loads every function at run time through SDL 3's
`SDL_Vulkan_GetVkGetInstanceProcAddr` (`port/src/gpu_vk.c`); it never links against the Vulkan loader.
