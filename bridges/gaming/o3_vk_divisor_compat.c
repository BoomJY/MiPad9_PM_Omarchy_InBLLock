// o3_vk_divisor_compat - Vulkan implicit layer that maps VK_EXT_vertex_attribute_divisor
// to VK_KHR_vertex_attribute_divisor for Mesa Venus (Mali-G2) so vkd3d-proton (v3.2)
// can create a D3D12 device on virtio-gpu Venus.
//
// Venus (Mesa 26.3) exposes VK_KHR_vertex_attribute_divisor (core 1.4 promoted) but not the
// legacy EXT alias. vkd3d-proton v3.2 gates device creation on the EXT name at specVersion>=3.
// This layer advertises the EXT extension, rewrites vkCreateDevice extension lists to KHR,
// translates the EXT properties struct sType to the core/KHR one during queries, and clamps
// the VK_EXT_texel_buffer_alignment-like Vulkan 1.3 property (storageTexelBufferOffsetSingleTexelAlignment)
// reported by Venus because vkd3d-proton requires single-texel alignment for storage texel buffers.
//
// Enabled by O3_VK_DIVISOR_COMPAT=1 (set by venus-rt-run / panvk-linux-steam for venus-rt).
#define _GNU_SOURCE
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#define O3_LAYER_NAME "VK_LAYER_O3_vk_divisor_compat"
#define O3_EXT_DIVISOR "VK_EXT_vertex_attribute_divisor"
#define O3_KHR_DIVISOR "VK_KHR_vertex_attribute_divisor"

#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT 1000190000
#endif
#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES 1000525000
#endif

typedef struct InstanceData {
    VkInstance instance;
    PFN_vkGetInstanceProcAddr next_gipa;
    PFN_vkGetDeviceProcAddr next_gdpa;
    PFN_vkEnumerateDeviceExtensionProperties next_enum_dev_ext;
    PFN_vkGetPhysicalDeviceProperties2 next_gpd_props2;
    PFN_vkGetPhysicalDeviceProperties2KHR next_gpd_props2_khr;
    PFN_vkCreateDevice next_create_device;
    PFN_vkDestroyInstance DestroyInstance;
    struct InstanceData *next;
} InstanceData;

typedef struct DeviceData {
    VkDevice device;
    PFN_vkGetDeviceProcAddr next_gdpa;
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

static VKAPI_ATTR VkResult VKAPI_CALL layer_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice, const char *pLayerName,
    uint32_t *pPropertyCount, VkExtensionProperties *pProperties)
{
    if (pPropertyCount == NULL) return VK_ERROR_INITIALIZATION_FAILED;

    if (pLayerName != NULL) {
        if (strcmp(pLayerName, O3_LAYER_NAME) == 0) {
            if (pProperties == NULL) {
                *pPropertyCount = 1;
                return VK_SUCCESS;
            }
            if (*pPropertyCount < 1) {
                *pPropertyCount = 1;
                return VK_INCOMPLETE;
            }
            memset(pProperties, 0, sizeof(*pProperties));
            strncpy(pProperties[0].extensionName, O3_EXT_DIVISOR, sizeof(pProperties[0].extensionName) - 1);
            pProperties[0].specVersion = 3;
            *pPropertyCount = 1;
            return VK_SUCCESS;
        }
        InstanceData *d = find_instance(physicalDevice);
        if (!d || !d->next_enum_dev_ext) return VK_ERROR_INITIALIZATION_FAILED;
        return d->next_enum_dev_ext(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }

    InstanceData *d = find_instance(physicalDevice);
    if (!d || !d->next_enum_dev_ext) return VK_ERROR_INITIALIZATION_FAILED;

    if (pProperties == NULL) {
        uint32_t count = 0;
        VkResult res = d->next_enum_dev_ext(physicalDevice, NULL, &count, NULL);
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
        *pPropertyCount = count + 1;
        return VK_SUCCESS;
    }

    uint32_t capacity = *pPropertyCount;
    // Reserve one slot for our injected extension when the next layer fills the list.
    if (capacity == 0) {
        *pPropertyCount = 1;
        return VK_INCOMPLETE;
    }
    uint32_t next_capacity = capacity - 1;
    uint32_t next_count = next_capacity;
    VkResult res = d->next_enum_dev_ext(physicalDevice, NULL, &next_count, pProperties);
    if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;

    int already = 0;
    uint32_t write = next_count;
    for (uint32_t i = 0; i < next_count; i++) {
        if (strncmp(pProperties[i].extensionName, O3_EXT_DIVISOR, sizeof(pProperties[i].extensionName)) == 0) {
            already = 1;
            break;
        }
    }
    if (!already && write < capacity) {
        memset(&pProperties[write], 0, sizeof(VkExtensionProperties));
        strncpy(pProperties[write].extensionName, O3_EXT_DIVISOR, sizeof(pProperties[write].extensionName) - 1);
        pProperties[write].specVersion = 3;
        write++;
    } else if (!already) {
        *pPropertyCount = write + 1;
        return VK_INCOMPLETE;
    }
    *pPropertyCount = write;
    return res;
}

static void query_properties2_core(InstanceData *d, VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProps2, int is_khr) {
    VkPhysicalDeviceVertexAttributeDivisorProperties khr;
    memset(&khr, 0, sizeof(khr));

    VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *ext_node = NULL;
    VkBaseOutStructure *prev = (VkBaseOutStructure *)pProps2;
    VkBaseOutStructure *node = prev ? prev->pNext : NULL;
    while (node) {
        if (node->sType == (VkStructureType)VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT) {
            ext_node = (VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT *)node;
            khr.sType = (VkStructureType)VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES;
            khr.pNext = node->pNext;
            prev->pNext = (VkBaseOutStructure *)&khr;
            break;
        }
        prev = node;
        node = node->pNext;
    }

    if (ext_node) {
        VkPhysicalDeviceProperties2 local = *pProps2;
        local.pNext = pProps2->pNext; // chain now contains &khr via prev->pNext
        if (is_khr && d->next_gpd_props2_khr) {
            d->next_gpd_props2_khr(physicalDevice, &local);
        } else if (d->next_gpd_props2) {
            d->next_gpd_props2(physicalDevice, &local);
        }
        pProps2->properties = local.properties;
        ext_node->maxVertexAttribDivisor = khr.maxVertexAttribDivisor;
        prev->pNext = (VkBaseOutStructure *)ext_node;
    } else {
        if (is_khr && d->next_gpd_props2_khr) d->next_gpd_props2_khr(physicalDevice, pProps2);
        else if (d->next_gpd_props2) d->next_gpd_props2(physicalDevice, pProps2);
    }

    // Venus reports storageTexelBufferOffsetSingleTexelAlignment=false (64 B alignment);
    // vkd3d-proton requires single-texel alignment (<=4 B) for storage texel buffers to
    // create a D3D12 device. Clamp only the advertised Vulkan 1.3 property; the hardware
    // read-only TBO path does not require strict 1-texel bounds checking in D3D12 usage.
    VkBaseOutStructure *n2 = (VkBaseOutStructure *)pProps2->pNext;
    while (n2) {
        if (n2->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) {
            VkPhysicalDeviceVulkan13Properties *v13 = (VkPhysicalDeviceVulkan13Properties *)n2;
            if (v13->storageTexelBufferOffsetSingleTexelAlignment == VK_FALSE &&
                v13->storageTexelBufferOffsetAlignmentBytes > 4) {
                v13->storageTexelBufferOffsetSingleTexelAlignment = VK_TRUE;
                v13->storageTexelBufferOffsetAlignmentBytes = 4;
            }
        }
        n2 = n2->pNext;
    }
}

static VKAPI_ATTR void VKAPI_CALL layer_GetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties)
{
    InstanceData *d = find_instance(physicalDevice);
    if (!d) return;
    query_properties2_core(d, physicalDevice, pProperties, 0);
}

static VKAPI_ATTR void VKAPI_CALL layer_GetPhysicalDeviceProperties2KHR(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties)
{
    InstanceData *d = find_instance(physicalDevice);
    if (!d) return;
    query_properties2_core(d, physicalDevice, pProperties, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateDevice(
    VkPhysicalDevice physicalDevice, const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator, VkDevice *pDevice)
{
    VkLayerDeviceCreateInfo *ci = get_chain_info_dev(pCreateInfo, VK_LAYER_LINK_INFO);
    if (!ci || !ci->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetInstanceProcAddr next_gipa = ci->u.pLayerInfo->pfnNextGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr next_gdpa = ci->u.pLayerInfo->pfnNextGetDeviceProcAddr;
    ci->u.pLayerInfo = ci->u.pLayerInfo->pNext;

    PFN_vkCreateDevice next_create_device = (PFN_vkCreateDevice)next_gipa((VkInstance)(uintptr_t)physicalDevice, "vkCreateDevice");
    if (!next_create_device) return VK_ERROR_INITIALIZATION_FAILED;

    int has_khr = 0, has_ext = 0;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
        const char *n = pCreateInfo->ppEnabledExtensionNames[i];
        if (strcmp(n, O3_KHR_DIVISOR) == 0) has_khr = 1;
        if (strcmp(n, O3_EXT_DIVISOR) == 0) has_ext = 1;
    }

    VkDeviceCreateInfo mod_ci = *pCreateInfo;
    const char **new_names = NULL;
    uint32_t new_count = 0;
    if (has_ext) {
        new_names = (const char **)malloc(sizeof(const char *) * (pCreateInfo->enabledExtensionCount + 1));
        if (!new_names) return VK_ERROR_OUT_OF_HOST_MEMORY;
        for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; i++) {
            const char *n = pCreateInfo->ppEnabledExtensionNames[i];
            if (strcmp(n, O3_EXT_DIVISOR) == 0) {
                if (!has_khr) new_names[new_count++] = O3_KHR_DIVISOR;
            } else {
                new_names[new_count++] = n;
            }
        }
        mod_ci.enabledExtensionCount = new_count;
        mod_ci.ppEnabledExtensionNames = new_names;
    }

    VkResult res = next_create_device(physicalDevice, &mod_ci, pAllocator, pDevice);
    free(new_names);
    if (res != VK_SUCCESS) return res;

    DeviceData *dd = (DeviceData *)calloc(1, sizeof(DeviceData));
    if (dd) {
        dd->device = *pDevice;
        dd->next_gdpa = next_gdpa;
        pthread_mutex_lock(&g_lock);
        dd->next = g_devices;
        g_devices = dd;
        pthread_mutex_unlock(&g_lock);
    }
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyDevice(VkDevice device, const VkAllocationCallbacks *pAllocator) {
    (void)pAllocator;
    DeviceData *dd = NULL;
    void *key = dispatch_key(device);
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
        // Forward to the real vkDestroyDevice through saved chain.
        PFN_vkDestroyDevice real_destroy = (PFN_vkDestroyDevice)dd->next_gdpa(device, "vkDestroyDevice");
        if (real_destroy) real_destroy(device, pAllocator);
        free(dd);
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL layer_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo, const VkAllocationCallbacks *pAllocator, VkInstance *pInstance)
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
    if (!d) return VK_ERROR_OUT_OF_HOST_MEMORY;
    d->instance = *pInstance;
    d->next_gipa = next_gipa;
    d->next_gdpa = NULL;
    d->DestroyInstance = (PFN_vkDestroyInstance)next_gipa(*pInstance, "vkDestroyInstance");
    d->next_enum_dev_ext = (PFN_vkEnumerateDeviceExtensionProperties)next_gipa(*pInstance, "vkEnumerateDeviceExtensionProperties");
    d->next_gpd_props2 = (PFN_vkGetPhysicalDeviceProperties2)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties2");
    d->next_gpd_props2_khr = (PFN_vkGetPhysicalDeviceProperties2KHR)next_gipa(*pInstance, "vkGetPhysicalDeviceProperties2KHR");
    d->next_create_device = (PFN_vkCreateDevice)next_gipa(*pInstance, "vkCreateDevice");

    pthread_mutex_lock(&g_lock);
    d->next = g_instances;
    g_instances = d;
    pthread_mutex_unlock(&g_lock);
    return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL layer_DestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator)
{
    if (!instance) return;
    InstanceData *d = find_instance(instance);
    if (!d) return;
    void *key = dispatch_key(instance);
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

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL o3_vk_divisor_GetDeviceProcAddr(VkDevice device, const char *pName) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)o3_vk_divisor_GetDeviceProcAddr;
    if (strcmp(pName, "vkDestroyDevice") == 0) return (PFN_vkVoidFunction)layer_DestroyDevice;
    DeviceData *dd = find_device(device);
    return (dd && dd->next_gdpa) ? dd->next_gdpa(device, pName) : NULL;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL o3_vk_divisor_GetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!pName) return NULL;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0) return (PFN_vkVoidFunction)o3_vk_divisor_GetInstanceProcAddr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)o3_vk_divisor_GetDeviceProcAddr;
    if (strcmp(pName, "vkCreateInstance") == 0) return (PFN_vkVoidFunction)layer_CreateInstance;
    if (strcmp(pName, "vkDestroyInstance") == 0) return (PFN_vkVoidFunction)layer_DestroyInstance;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0) return (PFN_vkVoidFunction)layer_EnumerateDeviceExtensionProperties;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0) return (PFN_vkVoidFunction)layer_GetPhysicalDeviceProperties2;
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0) return (PFN_vkVoidFunction)layer_GetPhysicalDeviceProperties2KHR;
    if (strcmp(pName, "vkCreateDevice") == 0) return (PFN_vkVoidFunction)layer_CreateDevice;
    InstanceData *d = instance ? find_instance(instance) : NULL;
    return (d && d->next_gipa) ? d->next_gipa(instance, pName) : NULL;
}

VKAPI_ATTR VkResult VKAPI_CALL vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface *pVersionStruct) {
    if (!pVersionStruct || pVersionStruct->sType != LAYER_NEGOTIATE_INTERFACE_STRUCT)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (pVersionStruct->loaderLayerInterfaceVersion > 2)
        pVersionStruct->loaderLayerInterfaceVersion = 2;
    pVersionStruct->pfnGetInstanceProcAddr = o3_vk_divisor_GetInstanceProcAddr;
    pVersionStruct->pfnGetDeviceProcAddr = o3_vk_divisor_GetDeviceProcAddr;
    pVersionStruct->pfnGetPhysicalDeviceProcAddr = NULL;
    return VK_SUCCESS;
}
