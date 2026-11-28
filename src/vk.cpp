#include "vk.h"

#include <windows.h>

#define VK_DEFINE(name) PFN_##name name;
VK_GLOBAL(VK_DEFINE)
VK_INSTANCE(VK_DEFINE)
VK_DEVICE(VK_DEFINE)
#undef VK_DEFINE

static PFN_vkGetInstanceProcAddr s_gipa;

bool vk_load_global()
{
    HMODULE m = LoadLibraryA("vulkan-1.dll");
    if (!m) return false;
    s_gipa = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(m, "vkGetInstanceProcAddr");
    if (!s_gipa) return false;
#define VK_LOAD(name) name = (PFN_##name)s_gipa(VK_NULL_HANDLE, #name);
    VK_GLOBAL(VK_LOAD)
#undef VK_LOAD
    return vkCreateInstance != nullptr;
}

void vk_load_instance(VkInstance inst)
{
#define VK_LOAD(name) name = (PFN_##name)s_gipa(inst, #name);
    VK_INSTANCE(VK_LOAD)
#undef VK_LOAD
}

void vk_load_device(VkDevice dev)
{
#define VK_LOAD(name) name = (PFN_##name)vkGetDeviceProcAddr(dev, #name);
    VK_DEVICE(VK_LOAD)
#undef VK_LOAD
}
