#include "vk.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#define VK_DEFINE(name) PFN_##name name;
VK_GLOBAL(VK_DEFINE)
VK_INSTANCE(VK_DEFINE)
VK_DEVICE(VK_DEFINE)
#undef VK_DEFINE

static PFN_vkGetInstanceProcAddr s_gipa;

bool vk_load_global()
{
#ifdef _WIN32
    HMODULE m = LoadLibraryA("vulkan-1.dll");
    if (!m) return false;
    s_gipa = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(m, "vkGetInstanceProcAddr");
#else
    void* m = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);   // kept loaded for the process's life
    if (!m) return false;
    s_gipa = (PFN_vkGetInstanceProcAddr)dlsym(m, "vkGetInstanceProcAddr");
#endif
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
