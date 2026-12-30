/*
 * VK_LAYER_O3_panvk_dxvk_compat
 * Lightweight Vulkan implicit layer enabling DXVK on official PanVK Mali-G2
 * releases (Preview 4+) without recompiling Mesa.
 *
 * Activates only when PANVK_G2_DXVK_COMPAT=1 is set in the environment.
 * Advertises the 4 core features required by DXVK (fillModeNonSolid,
 * multiViewport, shaderClipDistance, shaderCullDistance), masks them off
 * when forwarding vkCreateDevice if PanVK natively reports false, and
 * clamps non-FILL polygonMode to FILL in vkCreateGraphicsPipelines.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <pthread.h>
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

typedef struct InstanceData {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_vkDestroyInstance DestroyInstance;
    PFN_vkGetPhysicalDeviceFeatures GetPhysicalDeviceFeatures;
    PFN_vkGetPhysicalDeviceFeatures2 GetPhysicalDeviceFeatures2;
    PFN_vkGetPhysicalDeviceFeatures2KHR GetPhysicalDeviceFeatures2KHR;
    PFN_vkCreateDevice CreateDevice;
    struct InstanceData *next;
} InstanceData;

typedef struct DeviceData {
    VkDevice device;
    PFN_vkGetDeviceProcAddr next_gdpa;
    PFN_vkDestroyDevice DestroyDevice;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    struct DeviceData *next;
} DeviceData;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static InstanceData *g_instances = NULL;
static DeviceData *g_devices = NULL;

static void *dispatch_key(void *obj) {
    return *(void **)obj;
}

static InstanceData *find_instance(void *obj) {
    void *key = dispatch_key(obj);
    pthread_mutex_lock(&g_lock);
    InstanceData *it = g_instances;
    while (it) {
        if (dispatch_key(it->instance) == key) break;
        it = it->next;
    }
    pthread_mutex_unlock(&g_lock);
    return it;
}

static DeviceData *find_device(VkDevice dev) {
    void *key = dispatch_key(dev);
    pthread_mutex_lock(&g_lock);
    DeviceData *it = g_devices;
    while (it) {
        if (dispatch_key(it->device) == key) break;
        it = it->next;
    }
    pthread_mutex_unlock(&g_lock);
    return it;
}

static VkLayerInstanceCreateInfo *get_chain_info_inst(const VkInstanceCreateInfo *pCreateInfo, VkLayerFunction func) {
    VkLayerInstanceCreateInfo *ci = (VkLayerInstanceCreateInfo *)pCreateInfo->pNext;
    while (ci && !(ci->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO && ci->function == func)) {
        ci = (VkLayerInstanceCreateInfo *)ci->pNext;
    }
    return ci;
}

static VkLayerDeviceCreateInfo *get_chain_info_dev(const VkDeviceCreateInfo *pCreateInfo, VkLayerFunction func) {
    VkLayerDeviceCreateInfo *ci = (VkLayerDeviceCreateInfo *)pCreateInfo->pNext;
    while (ci && !(ci->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO && ci->function == func)) {
        ci = (VkLayerDeviceCreateInfo *)ci->pNext;
    }
    return ci;
}

static void patch_features(VkPhysicalDeviceFeatures *f) {
    if (!f) return;
    f->fillModeNonSolid = VK_TRUE;
    f->multiViewport = VK_TRUE;
    f->shaderClipDistance = VK_TRUE;
    f->shaderCullDistance = VK_TRUE;
    f->vertexPipelineStoresAndAtomics = VK_TRUE;
}

static void mask_features(VkPhysicalDeviceFeatures *req, const VkPhysicalDeviceFeatures *real) {
    if (!req || !real) return;
    if (!real->fillModeNonSolid) req->fillModeNonSolid = VK_FALSE;
    if (!real->multiViewport) req->multiViewport = VK_FALSE;
    if (!real->shaderClipDistance) req->shaderClipDistance = VK_FALSE;
    if (!real->shaderCullDistance) req->shaderCullDistance = VK_FALSE;
    if (!real->vertexPipelineStoresAndAtomics) req->vertexPipelineStoresAndAtomics = VK_FALSE;
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance)
{
    VkLayerInstanceCreateInfo *ci = get_chain_info_inst(pCreateInfo, VK_LAYER_LINK_INFO);
    if (!ci || !ci->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = ci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    ci->u.pLayerInfo = ci->u.pLayerInfo->pNext;

    PFN_vkCreateInstance next_create = (PFN_vkCreateInstance)next_gipa(NULL, "vkCreateInstance");
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkResult res = next_create(pCreateInfo, pAllocator, pInstance);
    if (res != VK_SUCCESS) return res;

    InstanceData *d = (InstanceData *)calloc(1, sizeof(InstanceData));
    d->instance = *pInstance;
    d->next_gipa = next_gipa;
    d->DestroyInstance = (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    d->GetPhysicalDeviceFeatures = (PFN_vkGetPhysicalDeviceFeatures)next_gipa(*pInstance, "vkGetPhysicalDeviceFeatures");
    d->GetPhysicalDeviceFeatures2 = (PFN_vkGetPhysicalDeviceFeatures2)next_gipa(*pInstance, "vkGetPhysicalDeviceFeatures2");
    d->GetPhysicalDeviceFeatures2KHR = (PFN_vkGetPhysicalDeviceFeatures2KHR)next_gipa(*pInstance, "vkGetPhysicalDeviceFeatures2KHR");
    d->CreateDevice = (PFN_vkCreateDevice)next_gipa(*pInstance, "vkCreateDevice");

    pthread_mutex_lock(&g_lock);
    d->next = g_instances;
    g_instances = d;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(
    VkInstance instance,
    const VkAllocationCallbacks *pAllocator)
{
    if (!instance) return;
    void *key = dispatch_key(instance);
    InstanceData *d = NULL;
    pthread_mutex_lock(&g_lock);
    InstanceData **pp = &g_instances;
    while (*pp) {
        if (dispatch_key((*pp)->instance) == key) {
            d = *pp;
            *pp = d->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_lock);
    if (d) {
        if (d->DestroyInstance) d->DestroyInstance(instance, pAllocator);
        free(d);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_GetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures *pFeatures)
{
    InstanceData *d = find_instance(physicalDevice);
    if (d && d->GetPhysicalDeviceFeatures) {
        d->GetPhysicalDeviceFeatures(physicalDevice, pFeatures);
        patch_features(pFeatures);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_GetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2 *pFeatures)
{
    InstanceData *d = find_instance(physicalDevice);
    if (d && d->GetPhysicalDeviceFeatures2) {
        d->GetPhysicalDeviceFeatures2(physicalDevice, pFeatures);
        if (pFeatures) patch_features(&pFeatures->features);
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_GetPhysicalDeviceFeatures2KHR(
    VkPhysicalDevice physicalDevice,
    VkPhysicalDeviceFeatures2 *pFeatures)
{
    InstanceData *d = find_instance(physicalDevice);
    if (d) {
        PFN_vkGetPhysicalDeviceFeatures2 fn = d->GetPhysicalDeviceFeatures2KHR ? d->GetPhysicalDeviceFeatures2KHR : d->GetPhysicalDeviceFeatures2;
        if (fn) {
            fn(physicalDevice, pFeatures);
            if (pFeatures) patch_features(&pFeatures->features);
        }
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice)
{
    VkLayerDeviceCreateInfo *ci = get_chain_info_dev(pCreateInfo, VK_LAYER_LINK_INFO);
    if (!ci || !ci->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = ci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = ci->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    ci->u.pLayerInfo = ci->u.pLayerInfo->pNext;

    InstanceData *id = find_instance(physicalDevice);
    PFN_vkCreateDevice next_create = id ? id->CreateDevice : (PFN_vkCreateDevice)next_gipa(NULL, "vkCreateDevice");
    if (!next_create) return VK_ERROR_INITIALIZATION_FAILED;

    VkPhysicalDeviceFeatures real_feat;
    memset(&real_feat, 0, sizeof(real_feat));
    if (id && id->GetPhysicalDeviceFeatures) {
        id->GetPhysicalDeviceFeatures(physicalDevice, &real_feat);
    }

    VkDeviceCreateInfo mod_ci = *pCreateInfo;
    VkPhysicalDeviceFeatures mod_feat;
    if (pCreateInfo->pEnabledFeatures) {
        mod_feat = *pCreateInfo->pEnabledFeatures;
        mask_features(&mod_feat, &real_feat);
        mod_ci.pEnabledFeatures = &mod_feat;
    }

    /* Also mask VkPhysicalDeviceFeatures2 in pNext if present (restore after call) */
    VkPhysicalDeviceFeatures2 *f2_node = NULL;
    VkPhysicalDeviceFeatures saved_f2;
    VkBaseOutStructure *node = (VkBaseOutStructure *)mod_ci.pNext;
    while (node) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
            f2_node = (VkPhysicalDeviceFeatures2 *)node;
            saved_f2 = f2_node->features;
            mask_features(&f2_node->features, &real_feat);
            break;
        }
        node = node->pNext;
    }

    VkResult res = next_create(physicalDevice, &mod_ci, pAllocator, pDevice);

    if (f2_node) {
        f2_node->features = saved_f2;
    }
    if (res != VK_SUCCESS) return res;

    DeviceData *dd = (DeviceData *)calloc(1, sizeof(DeviceData));
    dd->device = *pDevice;
    dd->next_gdpa = next_gdpa;
    dd->DestroyDevice = (PFN_vkDestroyDevice)next_gdpa(*pDevice, "vkDestroyDevice");
    dd->CreateGraphicsPipelines = (PFN_vkCreateGraphicsPipelines)next_gdpa(*pDevice, "vkCreateGraphicsPipelines");

    pthread_mutex_lock(&g_lock);
    dd->next = g_devices;
    g_devices = dd;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(
    VkDevice device,
    const VkAllocationCallbacks *pAllocator)
{
    if (!device) return;
    void *key = dispatch_key(device);
    DeviceData *dd = NULL;
    pthread_mutex_lock(&g_lock);
    DeviceData **pp = &g_devices;
    while (*pp) {
        if (dispatch_key((*pp)->device) == key) {
            dd = *pp;
            *pp = dd->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_lock);
    if (dd) {
        if (dd->DestroyDevice) dd->DestroyDevice(device, pAllocator);
        free(dd);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateGraphicsPipelines(
    VkDevice device,
    VkPipelineCache pipelineCache,
    uint32_t createInfoCount,
    const VkGraphicsPipelineCreateInfo *pCreateInfos,
    const VkAllocationCallbacks *pAllocator,
    VkPipeline *pPipelines)
{
    DeviceData *dd = find_device(device);
    if (!dd || !dd->CreateGraphicsPipelines) return VK_ERROR_INITIALIZATION_FAILED;

    int needs_patch = 0;
    for (uint32_t i = 0; i < createInfoCount; i++) {
        if (pCreateInfos[i].pRasterizationState &&
            pCreateInfos[i].pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL) {
            needs_patch = 1;
            break;
        }
    }
    if (!needs_patch) {
        return dd->CreateGraphicsPipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }

    VkGraphicsPipelineCreateInfo *infos = (VkGraphicsPipelineCreateInfo *)malloc(sizeof(*infos) * createInfoCount);
    VkPipelineRasterizationStateCreateInfo *rasts = (VkPipelineRasterizationStateCreateInfo *)malloc(sizeof(*rasts) * createInfoCount);
    if (!infos || !rasts) {
        free(infos);
        free(rasts);
        return dd->CreateGraphicsPipelines(device, pipelineCache, createInfoCount, pCreateInfos, pAllocator, pPipelines);
    }
    for (uint32_t i = 0; i < createInfoCount; i++) {
        infos[i] = pCreateInfos[i];
        if (pCreateInfos[i].pRasterizationState &&
            pCreateInfos[i].pRasterizationState->polygonMode != VK_POLYGON_MODE_FILL) {
            rasts[i] = *pCreateInfos[i].pRasterizationState;
            rasts[i].polygonMode = VK_POLYGON_MODE_FILL;
            infos[i].pRasterizationState = &rasts[i];
        }
    }
    VkResult res = dd->CreateGraphicsPipelines(device, pipelineCache, createInfoCount, infos, pAllocator, pPipelines);
    free(infos);
    free(rasts);
    return res;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL o3_dxvk_GetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)o3_dxvk_GetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0) return (PFN_vkVoidFunction)layer_DestroyDevice;
    if (strcmp(pName, "vkCreateGraphicsPipelines") == 0) return (PFN_vkVoidFunction)layer_CreateGraphicsPipelines;
    DeviceData *dd = find_device(device);
    return (dd && dd->next_gdpa) ? dd->next_gdpa(device, pName) : NULL;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL o3_dxvk_GetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)o3_dxvk_GetInstanceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)layer_CreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)layer_DestroyInstance;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0) return (PFN_vkVoidFunction)layer_GetPhysicalDeviceFeatures;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0) return (PFN_vkVoidFunction)layer_GetPhysicalDeviceFeatures2;
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0) return (PFN_vkVoidFunction)layer_GetPhysicalDeviceFeatures2KHR;
    if (strcmp(pName, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)layer_CreateDevice;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)o3_dxvk_GetDeviceProcAddr;
    InstanceData *d = instance ? find_instance(instance) : NULL;
    return (d && d->next_gipa) ? d->next_gipa(instance, pName) : NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pVersionStruct->loaderLayerInterfaceVersion > 2) {
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    }
    pVersionStruct->pfnGetInstanceProcAddr = o3_dxvk_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = o3_dxvk_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
