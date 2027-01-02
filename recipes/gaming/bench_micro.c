/*
 * bench_micro.c — standalone headless Vulkan 1.2 synthetic RADV microbenchmark.
 *
 * Dynamically loads libvulkan.1.dylib via dlopen() so it compiles cleanly on any
 * macOS toolchain without requiring Khronos Vulkan SDK headers at build time.
 *
 * Subtests:
 *   cs_rate   — tiny compute submits with timeline semaphore waits (--batch 1 & 16)
 *   ib_copy   — 4 KiB / 64 KiB / 512 KiB recorded command buffers (GPU + wall ms)
 *   desc_load — 64k scalar descriptor/UBO loads comparing HOST_VISIBLE vs DEVICE_LOCAL
 *               (plus VK_EXT_descriptor_buffer when supported)
 */

#define _DARWIN_C_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <mach-o/dyld.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ------------------------------------------------------------------------- */
/* Minimal Vulkan 1.2 + VK_EXT_descriptor_buffer ABI                         */
/* ------------------------------------------------------------------------- */

typedef uint32_t VkBool32;
typedef uint32_t VkFlags;
typedef uint64_t VkDeviceSize;
typedef uint64_t VkDeviceAddress;

typedef struct VkInstance_T *VkInstance;
typedef struct VkPhysicalDevice_T *VkPhysicalDevice;
typedef struct VkDevice_T *VkDevice;
typedef struct VkQueue_T *VkQueue;
typedef struct VkCommandBuffer_T *VkCommandBuffer;

typedef uint64_t VkSemaphore;
typedef uint64_t VkFence;
typedef uint64_t VkDeviceMemory;
typedef uint64_t VkBuffer;
typedef uint64_t VkShaderModule;
typedef uint64_t VkPipelineLayout;
typedef uint64_t VkPipeline;
typedef uint64_t VkDescriptorSetLayout;
typedef uint64_t VkDescriptorPool;
typedef uint64_t VkDescriptorSet;
typedef uint64_t VkCommandPool;
typedef uint64_t VkQueryPool;
typedef uint64_t VkSampler;
typedef uint64_t VkImage;

#define VK_NULL_HANDLE 0ULL
#define VK_TRUE 1U
#define VK_FALSE 0U
#define VK_API_VERSION_1_2 (((uint32_t)1 << 22) | ((uint32_t)2 << 12))
#define VK_MAX_PHYSICAL_DEVICE_NAME_SIZE 256
#define VK_UUID_SIZE 16
#define VK_MAX_MEMORY_TYPES 32
#define VK_MAX_MEMORY_HEAPS 16
#define VK_MAX_EXTENSION_NAME_SIZE 256
#define VK_MAX_DRIVER_NAME_SIZE 256
#define VK_MAX_DRIVER_INFO_SIZE 256
#define VK_WHOLE_SIZE (~0ULL)

typedef enum VkResult {
	VK_SUCCESS = 0,
	VK_NOT_READY = 1,
	VK_TIMEOUT = 2,
	VK_SUBOPTIMAL_KHR = 1000001003
} VkResult;

typedef enum VkStructureType {
	VK_STRUCTURE_TYPE_APPLICATION_INFO = 0,
	VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO = 1,
	VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO = 2,
	VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO = 3,
	VK_STRUCTURE_TYPE_SUBMIT_INFO = 4,
	VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO = 5,
	VK_STRUCTURE_TYPE_FENCE_CREATE_INFO = 8,
	VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO = 9,
	VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO = 11,
	VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO = 12,
	VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO = 16,
	VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO = 29,
	VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO = 18,
	VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO = 30,
	VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO = 32,
	VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO = 33,
	VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO = 34,
	VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET = 35,
	VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO = 39,
	VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO = 40,
	VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO = 42,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 = 1000059000,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 = 1000059001,
	VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO = 1000060000,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES = 52,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES = 1000207000,
	VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO = 1000207002,
	VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO = 1000207003,
	VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO = 1000207004,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES = 1000257000,
	VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO = 1000244001,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT = 1000316000,
	VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT = 1000316002,
	VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT = 1000316003,
	VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT = 1000316004,
	VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT = 1000316011
} VkStructureType;

enum {
	VK_QUEUE_GRAPHICS_BIT = 0x00000001,
	VK_QUEUE_COMPUTE_BIT = 0x00000002,
	VK_SHADER_STAGE_COMPUTE_BIT = 0x00000020,
	VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT = 0x00000001,
	VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT = 0x00000002,
	VK_MEMORY_PROPERTY_HOST_COHERENT_BIT = 0x00000004,
	VK_BUFFER_USAGE_TRANSFER_SRC_BIT = 0x00000001,
	VK_BUFFER_USAGE_TRANSFER_DST_BIT = 0x00000002,
	VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT = 0x00000010,
	VK_BUFFER_USAGE_STORAGE_BUFFER_BIT = 0x00000020,
	VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT = 0x00020000,
	VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT = 0x00400000,
	VK_SHARING_MODE_EXCLUSIVE = 0,
	VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT = 0x00000002,
	VK_COMMAND_BUFFER_LEVEL_PRIMARY = 0,
	VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT = 0x00000001,
	VK_PIPELINE_BIND_POINT_COMPUTE = 1,
	VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER = 6,
	VK_DESCRIPTOR_TYPE_STORAGE_BUFFER = 7,
	VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT = 0x00000010,
	VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT = 0x20000000,
	VK_SEMAPHORE_TYPE_TIMELINE = 1,
	VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT = 0x00000002,
	VK_QUERY_TYPE_TIMESTAMP = 2,
	VK_QUERY_RESULT_64_BIT = 0x00000001,
	VK_QUERY_RESULT_WAIT_BIT = 0x00000002,
	VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT = 0x00000001,
	VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT = 0x00000800,
	VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT = 0x00002000
};

typedef struct VkApplicationInfo {
	VkStructureType sType;
	const void *pNext;
	const char *pApplicationName;
	uint32_t applicationVersion;
	const char *pEngineName;
	uint32_t engineVersion;
	uint32_t apiVersion;
} VkApplicationInfo;

typedef struct VkInstanceCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	const VkApplicationInfo *pApplicationInfo;
	uint32_t enabledLayerCount;
	const char *const *ppEnabledLayerNames;
	uint32_t enabledExtensionCount;
	const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct VkExtensionProperties {
	char extensionName[VK_MAX_EXTENSION_NAME_SIZE];
	uint32_t specVersion;
} VkExtensionProperties;

typedef struct VkMemoryType {
	VkFlags propertyFlags;
	uint32_t heapIndex;
} VkMemoryType;

typedef struct VkMemoryHeap {
	VkDeviceSize size;
	VkFlags flags;
} VkMemoryHeap;

typedef struct VkPhysicalDeviceMemoryProperties {
	uint32_t memoryTypeCount;
	VkMemoryType memoryTypes[VK_MAX_MEMORY_TYPES];
	uint32_t memoryHeapCount;
	VkMemoryHeap memoryHeaps[VK_MAX_MEMORY_HEAPS];
} VkPhysicalDeviceMemoryProperties;

typedef struct VkExtent3D {
	uint32_t width;
	uint32_t height;
	uint32_t depth;
} VkExtent3D;

typedef struct VkQueueFamilyProperties {
	VkFlags queueFlags;
	uint32_t queueCount;
	uint32_t timestampValidBits;
	VkExtent3D minImageTransferGranularity;
} VkQueueFamilyProperties;

typedef struct VkPhysicalDeviceLimits {
	uint32_t head_u32[11];
	VkDeviceSize bufferImageGranularity;
	VkDeviceSize sparseAddressSpaceSize;
	uint32_t mid_u32[57];
	float mid_f[2];
	uint32_t viewportSubPixelBits;
	size_t minMemoryMapAlignment;
	VkDeviceSize minTexelBufferOffsetAlignment;
	VkDeviceSize minUniformBufferOffsetAlignment;
	VkDeviceSize minStorageBufferOffsetAlignment;
	int32_t minTexelOffset;
	uint32_t maxTexelOffset;
	int32_t minTexelGatherOffset;
	uint32_t maxTexelGatherOffset;
	float minInterpolationOffset;
	float maxInterpolationOffset;
	uint32_t subPixelInterpolationOffsetBits;
	uint32_t fb_u32[13];
	uint32_t maxSampleMaskWords;
	VkBool32 timestampComputeAndGraphics;
	float timestampPeriod;
	uint32_t tail_u32[4];
	float tail_f[6];
	VkBool32 tail_b[2];
	VkDeviceSize optimalBufferCopyOffsetAlignment;
	VkDeviceSize optimalBufferCopyRowPitchAlignment;
	VkDeviceSize nonCoherentAtomSize;
} VkPhysicalDeviceLimits;

typedef struct VkPhysicalDeviceSparseProperties {
	VkBool32 flags[5];
} VkPhysicalDeviceSparseProperties;

typedef struct VkPhysicalDeviceProperties {
	uint32_t apiVersion;
	uint32_t driverVersion;
	uint32_t vendorID;
	uint32_t deviceID;
	uint32_t deviceType;
	char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
	uint8_t pipelineCacheUUID[VK_UUID_SIZE];
	VkPhysicalDeviceLimits limits;
	VkPhysicalDeviceSparseProperties sparseProperties;
} VkPhysicalDeviceProperties;

_Static_assert(sizeof(VkPhysicalDeviceLimits) == 504, "VkPhysicalDeviceLimits ABI");
_Static_assert(sizeof(VkPhysicalDeviceProperties) == 824, "VkPhysicalDeviceProperties ABI");
_Static_assert(offsetof(VkPhysicalDeviceProperties, limits) == 296, "limits offset");
_Static_assert(offsetof(VkPhysicalDeviceLimits, timestampPeriod) == 424, "timestampPeriod offset");
_Static_assert(sizeof(VkPhysicalDeviceMemoryProperties) == 520, "MemoryProperties ABI");

typedef struct VkPhysicalDeviceProperties2 {
	VkStructureType sType;
	void *pNext;
	VkPhysicalDeviceProperties properties;
} VkPhysicalDeviceProperties2;

typedef struct VkPhysicalDeviceVulkan12Properties {
	VkStructureType sType;
	void *pNext;
	uint32_t driverID;
	char driverName[VK_MAX_DRIVER_NAME_SIZE];
	char driverInfo[VK_MAX_DRIVER_INFO_SIZE];
	uint8_t tail[204];
} VkPhysicalDeviceVulkan12Properties;

_Static_assert(sizeof(VkPhysicalDeviceVulkan12Properties) == 736, "VkPhysicalDeviceVulkan12Properties ABI");

typedef struct VkPhysicalDeviceFeatures2 {
	VkStructureType sType;
	void *pNext;
	VkBool32 features[55];
} VkPhysicalDeviceFeatures2;

typedef struct VkPhysicalDeviceTimelineSemaphoreFeatures {
	VkStructureType sType;
	void *pNext;
	VkBool32 timelineSemaphore;
} VkPhysicalDeviceTimelineSemaphoreFeatures;

typedef struct VkPhysicalDeviceBufferDeviceAddressFeatures {
	VkStructureType sType;
	void *pNext;
	VkBool32 bufferDeviceAddress;
	VkBool32 bufferDeviceAddressCaptureReplay;
	VkBool32 bufferDeviceAddressMultiDevice;
} VkPhysicalDeviceBufferDeviceAddressFeatures;

typedef struct VkPhysicalDeviceDescriptorBufferFeaturesEXT {
	VkStructureType sType;
	void *pNext;
	VkBool32 descriptorBuffer;
	VkBool32 descriptorBufferCaptureReplay;
	VkBool32 descriptorBufferImageLayoutIgnored;
	VkBool32 descriptorBufferPushDescriptors;
} VkPhysicalDeviceDescriptorBufferFeaturesEXT;

typedef struct VkPhysicalDeviceDescriptorBufferPropertiesEXT {
	VkStructureType sType;
	void *pNext;
	VkBool32 combinedImageSamplerDescriptorSingleArray;
	VkBool32 bufferlessPushDescriptors;
	VkBool32 allowSamplerImageViewPostSubmitCreation;
	VkDeviceSize descriptorBufferOffsetAlignment;
	uint32_t maxDescriptorBufferBindings;
	uint32_t maxResourceDescriptorBufferBindings;
	uint32_t maxSamplerDescriptorBufferBindings;
	uint32_t maxEmbeddedImmutableSamplerBindings;
	uint32_t maxEmbeddedImmutableSamplers;
	size_t bufferCaptureReplayDescriptorDataSize;
	size_t imageCaptureReplayDescriptorDataSize;
	size_t imageViewCaptureReplayDescriptorDataSize;
	size_t samplerCaptureReplayDescriptorDataSize;
	size_t accelerationStructureCaptureReplayDescriptorDataSize;
	size_t samplerDescriptorSize;
	size_t combinedImageSamplerDescriptorSize;
	size_t sampledImageDescriptorSize;
	size_t storageImageDescriptorSize;
	size_t uniformTexelBufferDescriptorSize;
	size_t robustUniformTexelBufferDescriptorSize;
	size_t storageTexelBufferDescriptorSize;
	size_t robustStorageTexelBufferDescriptorSize;
	size_t uniformBufferDescriptorSize;
	size_t robustUniformBufferDescriptorSize;
	size_t storageBufferDescriptorSize;
	size_t robustStorageBufferDescriptorSize;
	size_t inputAttachmentDescriptorSize;
	size_t accelerationStructureDescriptorSize;
	VkDeviceSize maxSamplerDescriptorBufferRange;
	VkDeviceSize maxResourceDescriptorBufferRange;
	VkDeviceSize samplerDescriptorBufferAddressSpaceSize;
	VkDeviceSize resourceDescriptorBufferAddressSpaceSize;
	VkDeviceSize descriptorBufferAddressSpaceSize;
} VkPhysicalDeviceDescriptorBufferPropertiesEXT;

_Static_assert(sizeof(VkPhysicalDeviceDescriptorBufferPropertiesEXT) == 256, "DescriptorBufferPropertiesEXT ABI");
_Static_assert(offsetof(VkPhysicalDeviceDescriptorBufferPropertiesEXT, uniformBufferDescriptorSize) == 168,
	       "uniformBufferDescriptorSize offset");

typedef struct VkDeviceQueueCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueFamilyIndex;
	uint32_t queueCount;
	const float *pQueuePriorities;
} VkDeviceQueueCreateInfo;

typedef struct VkDeviceCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueCreateInfoCount;
	const VkDeviceQueueCreateInfo *pQueueCreateInfos;
	uint32_t enabledLayerCount;
	const char *const *ppEnabledLayerNames;
	uint32_t enabledExtensionCount;
	const char *const *ppEnabledExtensionNames;
	const void *pEnabledFeatures;
} VkDeviceCreateInfo;

typedef struct VkCommandPoolCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queueFamilyIndex;
} VkCommandPoolCreateInfo;

typedef struct VkCommandBufferAllocateInfo {
	VkStructureType sType;
	const void *pNext;
	VkCommandPool commandPool;
	uint32_t level;
	uint32_t commandBufferCount;
} VkCommandBufferAllocateInfo;

typedef struct VkCommandBufferBeginInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	const void *pInheritanceInfo;
} VkCommandBufferBeginInfo;

typedef struct VkBufferCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	VkDeviceSize size;
	VkFlags usage;
	uint32_t sharingMode;
	uint32_t queueFamilyIndexCount;
	const uint32_t *pQueueFamilyIndices;
} VkBufferCreateInfo;

typedef struct VkMemoryRequirements {
	VkDeviceSize size;
	VkDeviceSize alignment;
	uint32_t memoryTypeBits;
} VkMemoryRequirements;

typedef struct VkMemoryAllocateFlagsInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t deviceMask;
} VkMemoryAllocateFlagsInfo;

typedef struct VkMemoryAllocateInfo {
	VkStructureType sType;
	const void *pNext;
	VkDeviceSize allocationSize;
	uint32_t memoryTypeIndex;
} VkMemoryAllocateInfo;

typedef struct VkBufferDeviceAddressInfo {
	VkStructureType sType;
	const void *pNext;
	VkBuffer buffer;
} VkBufferDeviceAddressInfo;

typedef struct VkShaderModuleCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	size_t codeSize;
	const uint32_t *pCode;
} VkShaderModuleCreateInfo;

typedef struct VkDescriptorSetLayoutBinding {
	uint32_t binding;
	uint32_t descriptorType;
	uint32_t descriptorCount;
	VkFlags stageFlags;
	const VkSampler *pImmutableSamplers;
} VkDescriptorSetLayoutBinding;

typedef struct VkDescriptorSetLayoutCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t bindingCount;
	const VkDescriptorSetLayoutBinding *pBindings;
} VkDescriptorSetLayoutCreateInfo;

typedef struct VkPushConstantRange {
	VkFlags stageFlags;
	uint32_t offset;
	uint32_t size;
} VkPushConstantRange;

typedef struct VkPipelineLayoutCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t setLayoutCount;
	const VkDescriptorSetLayout *pSetLayouts;
	uint32_t pushConstantRangeCount;
	const VkPushConstantRange *pPushConstantRanges;
} VkPipelineLayoutCreateInfo;

typedef struct VkPipelineShaderStageCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	VkFlags stage;
	VkShaderModule module;
	const char *pName;
	const void *pSpecializationInfo;
} VkPipelineShaderStageCreateInfo;

typedef struct VkComputePipelineCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	VkPipelineShaderStageCreateInfo stage;
	VkPipelineLayout layout;
	VkPipeline basePipelineHandle;
	int32_t basePipelineIndex;
} VkComputePipelineCreateInfo;

typedef struct VkDescriptorPoolSize {
	uint32_t type;
	uint32_t descriptorCount;
} VkDescriptorPoolSize;

typedef struct VkDescriptorPoolCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t maxSets;
	uint32_t poolSizeCount;
	const VkDescriptorPoolSize *pPoolSizes;
} VkDescriptorPoolCreateInfo;

typedef struct VkDescriptorSetAllocateInfo {
	VkStructureType sType;
	const void *pNext;
	VkDescriptorPool descriptorPool;
	uint32_t descriptorSetCount;
	const VkDescriptorSetLayout *pSetLayouts;
} VkDescriptorSetAllocateInfo;

typedef struct VkDescriptorBufferInfo {
	VkBuffer buffer;
	VkDeviceSize offset;
	VkDeviceSize range;
} VkDescriptorBufferInfo;

typedef struct VkWriteDescriptorSet {
	VkStructureType sType;
	const void *pNext;
	VkDescriptorSet dstSet;
	uint32_t dstBinding;
	uint32_t dstArrayElement;
	uint32_t descriptorCount;
	uint32_t descriptorType;
	const void *pImageInfo;
	const VkDescriptorBufferInfo *pBufferInfo;
	const void *pTexelBufferView;
} VkWriteDescriptorSet;

typedef struct VkSemaphoreTypeCreateInfo {
	VkStructureType sType;
	const void *pNext;
	uint32_t semaphoreType;
	uint64_t initialValue;
} VkSemaphoreTypeCreateInfo;

typedef struct VkSemaphoreCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
} VkSemaphoreCreateInfo;

typedef struct VkTimelineSemaphoreSubmitInfo {
	VkStructureType sType;
	const void *pNext;
	uint32_t waitSemaphoreValueCount;
	const uint64_t *pWaitSemaphoreValues;
	uint32_t signalSemaphoreValueCount;
	const uint64_t *pSignalSemaphoreValues;
} VkTimelineSemaphoreSubmitInfo;

typedef struct VkSemaphoreWaitInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t semaphoreCount;
	const VkSemaphore *pSemaphores;
	const uint64_t *pValues;
} VkSemaphoreWaitInfo;

typedef struct VkSubmitInfo {
	VkStructureType sType;
	const void *pNext;
	uint32_t waitSemaphoreCount;
	const VkSemaphore *pWaitSemaphores;
	const VkFlags *pWaitDstStageMask;
	uint32_t commandBufferCount;
	const VkCommandBuffer *pCommandBuffers;
	uint32_t signalSemaphoreCount;
	const VkSemaphore *pSignalSemaphores;
} VkSubmitInfo;

typedef struct VkFenceCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
} VkFenceCreateInfo;

typedef struct VkQueryPoolCreateInfo {
	VkStructureType sType;
	const void *pNext;
	VkFlags flags;
	uint32_t queryType;
	uint32_t queryCount;
	VkFlags pipelineStatistics;
} VkQueryPoolCreateInfo;

typedef struct VkDescriptorAddressInfoEXT {
	VkStructureType sType;
	void *pNext;
	VkDeviceAddress address;
	VkDeviceSize range;
	uint32_t format;
} VkDescriptorAddressInfoEXT;

typedef struct VkDescriptorBufferBindingInfoEXT {
	VkStructureType sType;
	const void *pNext;
	VkDeviceAddress address;
	VkFlags usage;
} VkDescriptorBufferBindingInfoEXT;

typedef union VkDescriptorDataEXT {
	const VkSampler *pSampler;
	const void *pPtr;
	const VkDescriptorAddressInfoEXT *pUniformBuffer;
	const VkDescriptorAddressInfoEXT *pStorageBuffer;
	VkDeviceAddress accelerationStructure;
} VkDescriptorDataEXT;

typedef struct VkDescriptorGetInfoEXT {
	VkStructureType sType;
	const void *pNext;
	uint32_t type;
	VkDescriptorDataEXT data;
} VkDescriptorGetInfoEXT;

_Static_assert(sizeof(VkDescriptorGetInfoEXT) == 32, "VkDescriptorGetInfoEXT ABI");
_Static_assert(sizeof(VkDescriptorAddressInfoEXT) == 40, "VkDescriptorAddressInfoEXT ABI");
_Static_assert(sizeof(VkDescriptorBufferBindingInfoEXT) == 32, "VkDescriptorBufferBindingInfoEXT ABI");

typedef void (*PFN_vkVoidFunction)(void);
typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef PFN_vkVoidFunction (*PFN_vkGetDeviceProcAddr)(VkDevice, const char *);

/* ------------------------------------------------------------------------- */
/* Pre-validated SPIR-V compute shaders                                      */
/* ------------------------------------------------------------------------- */

/*
 * GLSL source (cs):
 *   #version 450
 *   layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
 *   layout(set = 0, binding = 0) writeonly buffer OutBuf { uint v[]; };
 *   layout(push_constant) uniform PC { uint val; } pc;
 *   void main() { v[0] = pc.val; }
 */
static const uint32_t k_spv_cs[] = {
	0x07230203u, 0x00010000u, 0x0008000bu, 0x00000018u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
	0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
	0x0005000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00060010u, 0x00000004u, 0x00000011u,
	0x00000001u, 0x00000001u, 0x00000001u, 0x00040047u, 0x00000007u, 0x00000006u, 0x00000004u, 0x00030047u,
	0x00000008u, 0x00000003u, 0x00040048u, 0x00000008u, 0x00000000u, 0x00000019u, 0x00050048u, 0x00000008u,
	0x00000000u, 0x00000023u, 0x00000000u, 0x00030047u, 0x0000000au, 0x00000019u, 0x00040047u, 0x0000000au,
	0x00000021u, 0x00000000u, 0x00040047u, 0x0000000au, 0x00000022u, 0x00000000u, 0x00030047u, 0x0000000du,
	0x00000002u, 0x00050048u, 0x0000000du, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000017u,
	0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u, 0x00000003u, 0x00000002u, 0x00040015u,
	0x00000006u, 0x00000020u, 0x00000000u, 0x0003001du, 0x00000007u, 0x00000006u, 0x0003001eu, 0x00000008u,
	0x00000007u, 0x00040020u, 0x00000009u, 0x00000002u, 0x00000008u, 0x0004003bu, 0x00000009u, 0x0000000au,
	0x00000002u, 0x00040015u, 0x0000000bu, 0x00000020u, 0x00000001u, 0x0004002bu, 0x0000000bu, 0x0000000cu,
	0x00000000u, 0x0003001eu, 0x0000000du, 0x00000006u, 0x00040020u, 0x0000000eu, 0x00000009u, 0x0000000du,
	0x0004003bu, 0x0000000eu, 0x0000000fu, 0x00000009u, 0x00040020u, 0x00000010u, 0x00000009u, 0x00000006u,
	0x00040020u, 0x00000013u, 0x00000002u, 0x00000006u, 0x00040017u, 0x00000015u, 0x00000006u, 0x00000003u,
	0x0004002bu, 0x00000006u, 0x00000016u, 0x00000001u, 0x0006002cu, 0x00000015u, 0x00000017u, 0x00000016u,
	0x00000016u, 0x00000016u, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u, 0x000200f8u,
	0x00000005u, 0x00050041u, 0x00000010u, 0x00000011u, 0x0000000fu, 0x0000000cu, 0x0004003du, 0x00000006u,
	0x00000012u, 0x00000011u, 0x00060041u, 0x00000013u, 0x00000014u, 0x0000000au, 0x0000000cu, 0x0000000cu,
	0x0003003eu, 0x00000014u, 0x00000012u, 0x000100fdu, 0x00010038u,
};

/*
 * GLSL source (desc):
 *   #version 450
 *   layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
 *   layout(set = 0, binding = 0) uniform DataUBO { uvec4 data[1024]; };
 *   layout(set = 0, binding = 1) writeonly buffer OutBuf { uint out_val[]; };
 *   layout(push_constant) uniform PC { uint count; uint stride; } pc;
 *   void main() {
 *       uint acc = 0u;
 *       for (uint i = 0u; i < pc.count; ++i) {
 *           uvec4 v = data[(i * pc.stride) & 1023u];
 *           acc ^= v.x ^ v.y ^ v.z ^ v.w;
 *       }
 *       if (gl_LocalInvocationIndex == 0u && gl_WorkGroupID.x == 0u) out_val[0] = acc;
 *   }
 */
static const uint32_t k_spv_desc[] = {
	0x07230203u, 0x00010000u, 0x0008000bu, 0x00000057u, 0x00000000u, 0x00020011u, 0x00000001u, 0x0006000bu,
	0x00000001u, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0x00000000u, 0x0003000eu, 0x00000000u, 0x00000001u,
	0x0007000fu, 0x00000005u, 0x00000004u, 0x6e69616du, 0x00000000u, 0x00000040u, 0x00000047u, 0x00060010u,
	0x00000004u, 0x00000011u, 0x00000040u, 0x00000001u, 0x00000001u, 0x00030047u, 0x00000011u, 0x00000002u,
	0x00050048u, 0x00000011u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00050048u, 0x00000011u, 0x00000001u,
	0x00000023u, 0x00000004u, 0x00040047u, 0x0000001fu, 0x00000006u, 0x00000010u, 0x00030047u, 0x00000020u,
	0x00000002u, 0x00050048u, 0x00000020u, 0x00000000u, 0x00000023u, 0x00000000u, 0x00040047u, 0x00000022u,
	0x00000021u, 0x00000000u, 0x00040047u, 0x00000022u, 0x00000022u, 0x00000000u, 0x00040047u, 0x00000040u,
	0x0000000bu, 0x0000001du, 0x00040047u, 0x00000047u, 0x0000000bu, 0x0000001au, 0x00040047u, 0x0000004eu,
	0x00000006u, 0x00000004u, 0x00030047u, 0x0000004fu, 0x00000003u, 0x00040048u, 0x0000004fu, 0x00000000u,
	0x00000019u, 0x00050048u, 0x0000004fu, 0x00000000u, 0x00000023u, 0x00000000u, 0x00030047u, 0x00000051u,
	0x00000019u, 0x00040047u, 0x00000051u, 0x00000021u, 0x00000001u, 0x00040047u, 0x00000051u, 0x00000022u,
	0x00000000u, 0x00040047u, 0x00000056u, 0x0000000bu, 0x00000019u, 0x00020013u, 0x00000002u, 0x00030021u,
	0x00000003u, 0x00000002u, 0x00040015u, 0x00000006u, 0x00000020u, 0x00000000u, 0x00040020u, 0x00000007u,
	0x00000007u, 0x00000006u, 0x0004002bu, 0x00000006u, 0x00000009u, 0x00000000u, 0x0004001eu, 0x00000011u,
	0x00000006u, 0x00000006u, 0x00040020u, 0x00000012u, 0x00000009u, 0x00000011u, 0x0004003bu, 0x00000012u,
	0x00000013u, 0x00000009u, 0x00040015u, 0x00000014u, 0x00000020u, 0x00000001u, 0x0004002bu, 0x00000014u,
	0x00000015u, 0x00000000u, 0x00040020u, 0x00000016u, 0x00000009u, 0x00000006u, 0x00020014u, 0x00000019u,
	0x00040017u, 0x0000001bu, 0x00000006u, 0x00000004u, 0x00040020u, 0x0000001cu, 0x00000007u, 0x0000001bu,
	0x0004002bu, 0x00000006u, 0x0000001eu, 0x00000400u, 0x0004001cu, 0x0000001fu, 0x0000001bu, 0x0000001eu,
	0x0003001eu, 0x00000020u, 0x0000001fu, 0x00040020u, 0x00000021u, 0x00000002u, 0x00000020u, 0x0004003bu,
	0x00000021u, 0x00000022u, 0x00000002u, 0x0004002bu, 0x00000014u, 0x00000024u, 0x00000001u, 0x0004002bu,
	0x00000006u, 0x00000028u, 0x000003ffu, 0x00040020u, 0x0000002au, 0x00000002u, 0x0000001bu, 0x0004002bu,
	0x00000006u, 0x0000002fu, 0x00000001u, 0x0004002bu, 0x00000006u, 0x00000033u, 0x00000002u, 0x0004002bu,
	0x00000006u, 0x00000037u, 0x00000003u, 0x00040020u, 0x0000003fu, 0x00000001u, 0x00000006u, 0x0004003bu,
	0x0000003fu, 0x00000040u, 0x00000001u, 0x00040017u, 0x00000045u, 0x00000006u, 0x00000003u, 0x00040020u,
	0x00000046u, 0x00000001u, 0x00000045u, 0x0004003bu, 0x00000046u, 0x00000047u, 0x00000001u, 0x0003001du,
	0x0000004eu, 0x00000006u, 0x0003001eu, 0x0000004fu, 0x0000004eu, 0x00040020u, 0x00000050u, 0x00000002u,
	0x0000004fu, 0x0004003bu, 0x00000050u, 0x00000051u, 0x00000002u, 0x00040020u, 0x00000053u, 0x00000002u,
	0x00000006u, 0x0004002bu, 0x00000006u, 0x00000055u, 0x00000040u, 0x0006002cu, 0x00000045u, 0x00000056u,
	0x00000055u, 0x0000002fu, 0x0000002fu, 0x00050036u, 0x00000002u, 0x00000004u, 0x00000000u, 0x00000003u,
	0x000200f8u, 0x00000005u, 0x0004003bu, 0x00000007u, 0x00000008u, 0x00000007u, 0x0004003bu, 0x00000007u,
	0x0000000au, 0x00000007u, 0x0004003bu, 0x0000001cu, 0x0000001du, 0x00000007u, 0x0003003eu, 0x00000008u,
	0x00000009u, 0x0003003eu, 0x0000000au, 0x00000009u, 0x000200f9u, 0x0000000bu, 0x000200f8u, 0x0000000bu,
	0x000400f6u, 0x0000000du, 0x0000000eu, 0x00000000u, 0x000200f9u, 0x0000000fu, 0x000200f8u, 0x0000000fu,
	0x0004003du, 0x00000006u, 0x00000010u, 0x0000000au, 0x00050041u, 0x00000016u, 0x00000017u, 0x00000013u,
	0x00000015u, 0x0004003du, 0x00000006u, 0x00000018u, 0x00000017u, 0x000500b0u, 0x00000019u, 0x0000001au,
	0x00000010u, 0x00000018u, 0x000400fau, 0x0000001au, 0x0000000cu, 0x0000000du, 0x000200f8u, 0x0000000cu,
	0x0004003du, 0x00000006u, 0x00000023u, 0x0000000au, 0x00050041u, 0x00000016u, 0x00000025u, 0x00000013u,
	0x00000024u, 0x0004003du, 0x00000006u, 0x00000026u, 0x00000025u, 0x00050084u, 0x00000006u, 0x00000027u,
	0x00000023u, 0x00000026u, 0x000500c7u, 0x00000006u, 0x00000029u, 0x00000027u, 0x00000028u, 0x00060041u,
	0x0000002au, 0x0000002bu, 0x00000022u, 0x00000015u, 0x00000029u, 0x0004003du, 0x0000001bu, 0x0000002cu,
	0x0000002bu, 0x0003003eu, 0x0000001du, 0x0000002cu, 0x00050041u, 0x00000007u, 0x0000002du, 0x0000001du,
	0x00000009u, 0x0004003du, 0x00000006u, 0x0000002eu, 0x0000002du, 0x00050041u, 0x00000007u, 0x00000030u,
	0x0000001du, 0x0000002fu, 0x0004003du, 0x00000006u, 0x00000031u, 0x00000030u, 0x000500c6u, 0x00000006u,
	0x00000032u, 0x0000002eu, 0x00000031u, 0x00050041u, 0x00000007u, 0x00000034u, 0x0000001du, 0x00000033u,
	0x0004003du, 0x00000006u, 0x00000035u, 0x00000034u, 0x000500c6u, 0x00000006u, 0x00000036u, 0x00000032u,
	0x00000035u, 0x00050041u, 0x00000007u, 0x00000038u, 0x0000001du, 0x00000037u, 0x0004003du, 0x00000006u,
	0x00000039u, 0x00000038u, 0x000500c6u, 0x00000006u, 0x0000003au, 0x00000036u, 0x00000039u, 0x0004003du,
	0x00000006u, 0x0000003bu, 0x00000008u, 0x000500c6u, 0x00000006u, 0x0000003cu, 0x0000003bu, 0x0000003au,
	0x0003003eu, 0x00000008u, 0x0000003cu, 0x000200f9u, 0x0000000eu, 0x000200f8u, 0x0000000eu, 0x0004003du,
	0x00000006u, 0x0000003du, 0x0000000au, 0x00050080u, 0x00000006u, 0x0000003eu, 0x0000003du, 0x00000024u,
	0x0003003eu, 0x0000000au, 0x0000003eu, 0x000200f9u, 0x0000000bu, 0x000200f8u, 0x0000000du, 0x0004003du,
	0x00000006u, 0x00000041u, 0x00000040u, 0x000500aau, 0x00000019u, 0x00000042u, 0x00000041u, 0x00000009u,
	0x000300f7u, 0x00000044u, 0x00000000u, 0x000400fau, 0x00000042u, 0x00000043u, 0x00000044u, 0x000200f8u,
	0x00000043u, 0x00050041u, 0x0000003fu, 0x00000048u, 0x00000047u, 0x00000009u, 0x0004003du, 0x00000006u,
	0x00000049u, 0x00000048u, 0x000500aau, 0x00000019u, 0x0000004au, 0x00000049u, 0x00000009u, 0x000200f9u,
	0x00000044u, 0x000200f8u, 0x00000044u, 0x000700f5u, 0x00000019u, 0x0000004bu, 0x00000042u, 0x0000000du,
	0x0000004au, 0x00000043u, 0x000300f7u, 0x0000004du, 0x00000000u, 0x000400fau, 0x0000004bu, 0x0000004cu,
	0x0000004du, 0x000200f8u, 0x0000004cu, 0x0004003du, 0x00000006u, 0x00000052u, 0x00000008u, 0x00060041u,
	0x00000053u, 0x00000054u, 0x00000051u, 0x00000015u, 0x00000015u, 0x0003003eu, 0x00000054u, 0x00000052u,
	0x000200f9u, 0x0000004du, 0x000200f8u, 0x0000004du, 0x000100fdu, 0x00010038u,
};

/* ------------------------------------------------------------------------- */
/* Vulkan dispatch table                                                     */
/* ------------------------------------------------------------------------- */

struct vk_ctx {
	void *lib;
	PFN_vkGetInstanceProcAddr get_ipa;
	PFN_vkGetDeviceProcAddr get_dpa;
	VkInstance instance;
	VkPhysicalDevice phys;
	VkDevice device;
	VkQueue queue;
	uint32_t queue_family;
	VkCommandPool cmd_pool;

	VkPhysicalDeviceProperties props;
	VkPhysicalDeviceVulkan12Properties vk12_props;
	VkPhysicalDeviceMemoryProperties mem_props;
	bool has_timestamps;
	bool has_desc_buffer;
	VkPhysicalDeviceDescriptorBufferPropertiesEXT db_props;

	VkResult (*CreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
	void (*DestroyInstance)(VkInstance, const void *);
	VkResult (*EnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
	void (*GetPhysicalDeviceProperties2)(VkPhysicalDevice, VkPhysicalDeviceProperties2 *);
	void (*GetPhysicalDeviceFeatures2)(VkPhysicalDevice, VkPhysicalDeviceFeatures2 *);
	void (*GetPhysicalDeviceMemoryProperties)(VkPhysicalDevice, VkPhysicalDeviceMemoryProperties *);
	void (*GetPhysicalDeviceQueueFamilyProperties)(VkPhysicalDevice, uint32_t *, VkQueueFamilyProperties *);
	VkResult (*EnumerateDeviceExtensionProperties)(VkPhysicalDevice, const char *, uint32_t *,
						       VkExtensionProperties *);
	VkResult (*CreateDevice)(VkPhysicalDevice, const VkDeviceCreateInfo *, const void *, VkDevice *);

	void (*DestroyDevice)(VkDevice, const void *);
	void (*GetDeviceQueue)(VkDevice, uint32_t, uint32_t, VkQueue *);
	VkResult (*QueueSubmit)(VkQueue, uint32_t, const VkSubmitInfo *, VkFence);
	VkResult (*QueueWaitIdle)(VkQueue);
	VkResult (*DeviceWaitIdle)(VkDevice);
	VkResult (*CreateCommandPool)(VkDevice, const VkCommandPoolCreateInfo *, const void *, VkCommandPool *);
	void (*DestroyCommandPool)(VkDevice, VkCommandPool, const void *);
	VkResult (*AllocateCommandBuffers)(VkDevice, const VkCommandBufferAllocateInfo *, VkCommandBuffer *);
	void (*FreeCommandBuffers)(VkDevice, VkCommandPool, uint32_t, const VkCommandBuffer *);
	VkResult (*BeginCommandBuffer)(VkCommandBuffer, const VkCommandBufferBeginInfo *);
	VkResult (*EndCommandBuffer)(VkCommandBuffer);
	VkResult (*ResetCommandBuffer)(VkCommandBuffer, VkFlags);
	VkResult (*CreateBuffer)(VkDevice, const VkBufferCreateInfo *, const void *, VkBuffer *);
	void (*DestroyBuffer)(VkDevice, VkBuffer, const void *);
	void (*GetBufferMemoryRequirements)(VkDevice, VkBuffer, VkMemoryRequirements *);
	VkResult (*AllocateMemory)(VkDevice, const VkMemoryAllocateInfo *, const void *, VkDeviceMemory *);
	void (*FreeMemory)(VkDevice, VkDeviceMemory, const void *);
	VkResult (*MapMemory)(VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, VkFlags, void **);
	void (*UnmapMemory)(VkDevice, VkDeviceMemory);
	VkResult (*BindBufferMemory)(VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize);
	VkResult (*CreateShaderModule)(VkDevice, const VkShaderModuleCreateInfo *, const void *, VkShaderModule *);
	void (*DestroyShaderModule)(VkDevice, VkShaderModule, const void *);
	VkResult (*CreateDescriptorSetLayout)(VkDevice, const VkDescriptorSetLayoutCreateInfo *, const void *,
					      VkDescriptorSetLayout *);
	void (*DestroyDescriptorSetLayout)(VkDevice, VkDescriptorSetLayout, const void *);
	VkResult (*CreatePipelineLayout)(VkDevice, const VkPipelineLayoutCreateInfo *, const void *,
					 VkPipelineLayout *);
	void (*DestroyPipelineLayout)(VkDevice, VkPipelineLayout, const void *);
	VkResult (*CreateComputePipelines)(VkDevice, uint64_t, uint32_t, const VkComputePipelineCreateInfo *,
					   const void *, VkPipeline *);
	void (*DestroyPipeline)(VkDevice, VkPipeline, const void *);
	VkResult (*CreateDescriptorPool)(VkDevice, const VkDescriptorPoolCreateInfo *, const void *,
					 VkDescriptorPool *);
	void (*DestroyDescriptorPool)(VkDevice, VkDescriptorPool, const void *);
	VkResult (*AllocateDescriptorSets)(VkDevice, const VkDescriptorSetAllocateInfo *, VkDescriptorSet *);
	void (*UpdateDescriptorSets)(VkDevice, uint32_t, const VkWriteDescriptorSet *, uint32_t, const void *);
	VkResult (*CreateSemaphore)(VkDevice, const VkSemaphoreCreateInfo *, const void *, VkSemaphore *);
	void (*DestroySemaphore)(VkDevice, VkSemaphore, const void *);
	VkResult (*WaitSemaphores)(VkDevice, const VkSemaphoreWaitInfo *, uint64_t);
	VkResult (*CreateFence)(VkDevice, const VkFenceCreateInfo *, const void *, VkFence *);
	void (*DestroyFence)(VkDevice, VkFence, const void *);
	VkResult (*WaitForFences)(VkDevice, uint32_t, const VkFence *, VkBool32, uint64_t);
	VkResult (*ResetFences)(VkDevice, uint32_t, const VkFence *);
	VkResult (*CreateQueryPool)(VkDevice, const VkQueryPoolCreateInfo *, const void *, VkQueryPool *);
	void (*DestroyQueryPool)(VkDevice, VkQueryPool, const void *);
	VkResult (*GetQueryPoolResults)(VkDevice, VkQueryPool, uint32_t, uint32_t, size_t, void *, VkDeviceSize,
					VkFlags);
	void (*CmdBindPipeline)(VkCommandBuffer, uint32_t, VkPipeline);
	void (*CmdBindDescriptorSets)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t,
				      const VkDescriptorSet *, uint32_t, const uint32_t *);
	void (*CmdPushConstants)(VkCommandBuffer, VkPipelineLayout, VkFlags, uint32_t, uint32_t, const void *);
	void (*CmdDispatch)(VkCommandBuffer, uint32_t, uint32_t, uint32_t);
	void (*CmdResetQueryPool)(VkCommandBuffer, VkQueryPool, uint32_t, uint32_t);
	void (*CmdWriteTimestamp)(VkCommandBuffer, VkFlags, VkQueryPool, uint32_t);
	void (*CmdCopyBuffer)(VkCommandBuffer, VkBuffer, VkBuffer, uint32_t, const void *);

	VkDeviceAddress (*GetBufferDeviceAddress)(VkDevice, const VkBufferDeviceAddressInfo *);
	void (*GetDescriptorSetLayoutSizeEXT)(VkDevice, VkDescriptorSetLayout, VkDeviceSize *);
	void (*GetDescriptorSetLayoutBindingOffsetEXT)(VkDevice, VkDescriptorSetLayout, uint32_t, VkDeviceSize *);
	void (*GetDescriptorEXT)(VkDevice, const VkDescriptorGetInfoEXT *, size_t, void *);
	void (*CmdBindDescriptorBuffersEXT)(VkCommandBuffer, uint32_t, const VkDescriptorBufferBindingInfoEXT *);
	void (*CmdSetDescriptorBufferOffsetsEXT)(VkCommandBuffer, uint32_t, VkPipelineLayout, uint32_t, uint32_t,
						 const uint32_t *, const VkDeviceSize *);
};

/* ------------------------------------------------------------------------- */
/* Timing & stats helpers                                                    */
/* ------------------------------------------------------------------------- */

static uint64_t now_ns(void)
{
	return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int cmp_double(const void *a, const void *b)
{
	double da = *(const double *)a;
	double db = *(const double *)b;
	return (da > db) - (da < db);
}

struct stats_summary {
	double min;
	double p50;
	double p99;
	double max;
	double mean;
};

static struct stats_summary compute_stats(double *vals, size_t n)
{
	struct stats_summary s = {0};
	if (n == 0)
		return s;
	double sum = 0.0;
	for (size_t i = 0; i < n; i++)
		sum += vals[i];
	qsort(vals, n, sizeof(double), cmp_double);
	size_t i50 = (size_t)(0.50 * (double)(n - 1));
	size_t i99 = (size_t)(0.99 * (double)(n - 1));
	s.min = vals[0];
	s.p50 = vals[i50];
	s.p99 = vals[i99];
	s.max = vals[n - 1];
	s.mean = sum / (double)n;
	return s;
}

static int find_memory_type(const struct vk_ctx *vk, uint32_t type_bits, VkFlags required,
			    VkFlags preferred_absent)
{
	for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount; i++) {
		if ((type_bits & (1u << i)) == 0)
			continue;
		VkFlags flags = vk->mem_props.memoryTypes[i].propertyFlags;
		if ((flags & required) == required && (flags & preferred_absent) == 0)
			return (int)i;
	}
	for (uint32_t i = 0; i < vk->mem_props.memoryTypeCount; i++) {
		if ((type_bits & (1u << i)) == 0)
			continue;
		if ((vk->mem_props.memoryTypes[i].propertyFlags & required) == required)
			return (int)i;
	}
	return -1;
}

struct gpu_buf {
	VkBuffer buf;
	VkDeviceMemory mem;
	VkDeviceSize size;
	VkDeviceAddress addr;
	void *mapped;
};

static int create_buffer(const struct vk_ctx *vk, VkDeviceSize size, VkFlags usage,
			 VkFlags mem_req, VkFlags mem_avoid, bool need_addr, struct gpu_buf *out)
{
	memset(out, 0, sizeof(*out));
	out->size = size;
	VkBufferCreateInfo bci = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = size,
		.usage = usage | (need_addr ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0u),
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	if (vk->CreateBuffer(vk->device, &bci, NULL, &out->buf) != VK_SUCCESS)
		return -1;

	VkMemoryRequirements mr;
	vk->GetBufferMemoryRequirements(vk->device, out->buf, &mr);
	int mtype = find_memory_type(vk, mr.memoryTypeBits, mem_req, mem_avoid);
	if (mtype < 0) {
		vk->DestroyBuffer(vk->device, out->buf, NULL);
		out->buf = VK_NULL_HANDLE;
		return -1;
	}
	VkMemoryAllocateFlagsInfo afi = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
		.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
	};
	VkMemoryAllocateInfo mai = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		.pNext = need_addr ? &afi : NULL,
		.allocationSize = mr.size,
		.memoryTypeIndex = (uint32_t)mtype,
	};
	if (vk->AllocateMemory(vk->device, &mai, NULL, &out->mem) != VK_SUCCESS) {
		vk->DestroyBuffer(vk->device, out->buf, NULL);
		out->buf = VK_NULL_HANDLE;
		return -1;
	}
	if (vk->BindBufferMemory(vk->device, out->buf, out->mem, 0) != VK_SUCCESS) {
		vk->FreeMemory(vk->device, out->mem, NULL);
		vk->DestroyBuffer(vk->device, out->buf, NULL);
		memset(out, 0, sizeof(*out));
		return -1;
	}
	if (mem_req & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) {
		if (vk->MapMemory(vk->device, out->mem, 0, size, 0, &out->mapped) != VK_SUCCESS) {
			vk->FreeMemory(vk->device, out->mem, NULL);
			vk->DestroyBuffer(vk->device, out->buf, NULL);
			memset(out, 0, sizeof(*out));
			return -1;
		}
	}
	if (need_addr && vk->GetBufferDeviceAddress) {
		VkBufferDeviceAddressInfo ai = {
			.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
			.buffer = out->buf,
		};
		out->addr = vk->GetBufferDeviceAddress(vk->device, &ai);
	}
	return 0;
}

static void destroy_buffer(const struct vk_ctx *vk, struct gpu_buf *b)
{
	if (!b)
		return;
	if (b->mapped)
		vk->UnmapMemory(vk->device, b->mem);
	if (b->buf)
		vk->DestroyBuffer(vk->device, b->buf, NULL);
	if (b->mem)
		vk->FreeMemory(vk->device, b->mem, NULL);
	memset(b, 0, sizeof(*b));
}

struct buffer_copy_region {
	VkDeviceSize srcOffset;
	VkDeviceSize dstOffset;
	VkDeviceSize size;
};

static int upload_via_staging(const struct vk_ctx *vk, struct gpu_buf *dst, const void *src_data,
			      VkDeviceSize size)
{
	struct gpu_buf stg;
	if (create_buffer(vk, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			  0, false, &stg) != 0)
		return -1;
	memcpy(stg.mapped, src_data, (size_t)size);

	VkCommandBuffer cmd = NULL;
	VkCommandBufferAllocateInfo cai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = vk->cmd_pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	if (vk->AllocateCommandBuffers(vk->device, &cai, &cmd) != VK_SUCCESS) {
		destroy_buffer(vk, &stg);
		return -1;
	}
	VkCommandBufferBeginInfo cbi = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
		.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	vk->BeginCommandBuffer(cmd, &cbi);
	struct buffer_copy_region reg = {0, 0, size};
	vk->CmdCopyBuffer(cmd, stg.buf, dst->buf, 1, &reg);
	vk->EndCommandBuffer(cmd);

	VkSubmitInfo si = {
		.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		.commandBufferCount = 1,
		.pCommandBuffers = &cmd,
	};
	VkResult r = vk->QueueSubmit(vk->queue, 1, &si, VK_NULL_HANDLE);
	if (r == VK_SUCCESS)
		r = vk->QueueWaitIdle(vk->queue);
	vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	destroy_buffer(vk, &stg);
	return r == VK_SUCCESS ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Vulkan initialization                                                     */
/* ------------------------------------------------------------------------- */

static void *open_vulkan_loader(void)
{
	const char *env_vars[] = {"MACRDNA_VULKAN_LOADER", "SDL_VULKAN_LIBRARY", "CX_LIBVULKAN"};
	for (size_t i = 0; i < sizeof(env_vars) / sizeof(env_vars[0]); i++) {
		const char *p = getenv(env_vars[i]);
		if (p && p[0]) {
			void *h = dlopen(p, RTLD_NOW | RTLD_LOCAL);
			if (h)
				return h;
		}
	}

	char exe[4096];
	uint32_t sz = sizeof(exe);
	if (_NSGetExecutablePath(exe, &sz) == 0) {
		char *slash = strrchr(exe, '/');
		if (slash) {
			*slash = '\0';
			char cand[4200];
			snprintf(cand, sizeof(cand), "%s/../lib/libvulkan.1.dylib", exe);
			void *h = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
			if (h)
				return h;
			snprintf(cand, sizeof(cand), "%s/../../../lib/libvulkan.1.dylib", exe);
			h = dlopen(cand, RTLD_NOW | RTLD_LOCAL);
			if (h)
				return h;
		}
	}

	const char *paths[] = {
		"libvulkan.1.dylib",
		"/opt/homebrew/lib/libvulkan.1.dylib",
		"/usr/local/lib/libvulkan.1.dylib",
	};
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		void *h = dlopen(paths[i], RTLD_NOW | RTLD_LOCAL);
		if (h)
			return h;
	}
	return NULL;
}

#define LOAD_IPROC(vk, name)                                                           \
	do {                                                                           \
		(vk)->name = (void *)(vk)->get_ipa((vk)->instance, "vk" #name);        \
		if (!(vk)->name) {                                                     \
			fprintf(stderr, "bench_micro: missing vk%s\n", #name);         \
			return -1;                                                     \
		}                                                                      \
	} while (0)

#define LOAD_DPROC(vk, name)                                                           \
	do {                                                                           \
		(vk)->name = (void *)(vk)->get_dpa((vk)->device, "vk" #name);          \
		if (!(vk)->name) {                                                     \
			fprintf(stderr, "bench_micro: missing vk%s\n", #name);         \
			return -1;                                                     \
		}                                                                      \
	} while (0)

static int vk_ctx_init(struct vk_ctx *vk)
{
	memset(vk, 0, sizeof(*vk));
	vk->lib = open_vulkan_loader();
	if (!vk->lib) {
		fprintf(stderr, "bench_micro: unable to load libvulkan.1.dylib (%s)\n", dlerror());
		return -1;
	}
	vk->get_ipa = (PFN_vkGetInstanceProcAddr)dlsym(vk->lib, "vkGetInstanceProcAddr");
	if (!vk->get_ipa) {
		fprintf(stderr, "bench_micro: vkGetInstanceProcAddr not found\n");
		return -1;
	}
	vk->CreateInstance = (void *)vk->get_ipa(NULL, "vkCreateInstance");
	if (!vk->CreateInstance) {
		fprintf(stderr, "bench_micro: vkCreateInstance not found\n");
		return -1;
	}

	VkApplicationInfo app = {
		.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
		.pApplicationName = "macrdna-bench-micro",
		.applicationVersion = 1,
		.pEngineName = "macrdna",
		.engineVersion = 1,
		.apiVersion = VK_API_VERSION_1_2,
	};
	VkInstanceCreateInfo ici = {
		.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
		.pApplicationInfo = &app,
	};
	VkResult r = vk->CreateInstance(&ici, NULL, &vk->instance);
	if (r != VK_SUCCESS) {
		fprintf(stderr, "bench_micro: vkCreateInstance failed (%d)\n", r);
		return -1;
	}

	LOAD_IPROC(vk, DestroyInstance);
	LOAD_IPROC(vk, EnumeratePhysicalDevices);
	LOAD_IPROC(vk, GetPhysicalDeviceProperties2);
	LOAD_IPROC(vk, GetPhysicalDeviceFeatures2);
	LOAD_IPROC(vk, GetPhysicalDeviceMemoryProperties);
	LOAD_IPROC(vk, GetPhysicalDeviceQueueFamilyProperties);
	LOAD_IPROC(vk, EnumerateDeviceExtensionProperties);
	LOAD_IPROC(vk, CreateDevice);
	vk->get_dpa = (PFN_vkGetDeviceProcAddr)vk->get_ipa(vk->instance, "vkGetDeviceProcAddr");
	if (!vk->get_dpa) {
		fprintf(stderr, "bench_micro: vkGetDeviceProcAddr not found\n");
		return -1;
	}

	uint32_t dev_count = 0;
	if (vk->EnumeratePhysicalDevices(vk->instance, &dev_count, NULL) != VK_SUCCESS ||
	    dev_count == 0 || dev_count > 32) {
		fprintf(stderr, "bench_micro: no Vulkan physical devices found\n");
		return -1;
	}
	VkPhysicalDevice devs[32];
	if (vk->EnumeratePhysicalDevices(vk->instance, &dev_count, devs) != VK_SUCCESS ||
	    dev_count == 0) {
		fprintf(stderr, "bench_micro: vkEnumeratePhysicalDevices failed\n");
		return -1;
	}

	/* Prefer AMD (vendor 0x1002). */
	uint32_t chosen = 0;
	for (uint32_t i = 0; i < dev_count; i++) {
		VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		vk->GetPhysicalDeviceProperties2(devs[i], &p2);
		if (p2.properties.vendorID == 0x1002u) {
			chosen = i;
			break;
		}
	}
	vk->phys = devs[chosen];

	/* Check extensions for VK_EXT_descriptor_buffer. */
	uint32_t ext_count = 0;
	vk->EnumerateDeviceExtensionProperties(vk->phys, NULL, &ext_count, NULL);
	bool ext_desc_buf = false;
	if (ext_count > 0) {
		VkExtensionProperties *exts = calloc(ext_count, sizeof(*exts));
		if (exts) {
			vk->EnumerateDeviceExtensionProperties(vk->phys, NULL, &ext_count, exts);
			for (uint32_t i = 0; i < ext_count; i++) {
				if (strcmp(exts[i].extensionName, "VK_EXT_descriptor_buffer") == 0)
					ext_desc_buf = true;
			}
			free(exts);
		}
	}

	VkPhysicalDeviceDescriptorBufferFeaturesEXT db_feat_q = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
	};
	VkPhysicalDeviceBufferDeviceAddressFeatures bda_feat_q = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
		.pNext = ext_desc_buf ? &db_feat_q : NULL,
	};
	VkPhysicalDeviceTimelineSemaphoreFeatures ts_feat_q = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
		.pNext = &bda_feat_q,
	};
	VkPhysicalDeviceFeatures2 f2 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
		.pNext = &ts_feat_q,
	};
	vk->GetPhysicalDeviceFeatures2(vk->phys, &f2);
	if (!ts_feat_q.timelineSemaphore) {
		fprintf(stderr, "bench_micro: Vulkan 1.2 timelineSemaphore not supported\n");
		return -1;
	}
	vk->has_desc_buffer = ext_desc_buf && db_feat_q.descriptorBuffer && bda_feat_q.bufferDeviceAddress;

	vk->db_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT;
	vk->vk12_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES;
	vk->vk12_props.pNext = vk->has_desc_buffer ? &vk->db_props : NULL;
	VkPhysicalDeviceProperties2 props2 = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
		.pNext = &vk->vk12_props,
	};
	vk->GetPhysicalDeviceProperties2(vk->phys, &props2);
	vk->props = props2.properties;
	vk->GetPhysicalDeviceMemoryProperties(vk->phys, &vk->mem_props);

	uint32_t qcount = 0;
	vk->GetPhysicalDeviceQueueFamilyProperties(vk->phys, &qcount, NULL);
	if (qcount == 0 || qcount > 32) {
		fprintf(stderr, "bench_micro: no queue families found\n");
		return -1;
	}
	VkQueueFamilyProperties qprops[32];
	vk->GetPhysicalDeviceQueueFamilyProperties(vk->phys, &qcount, qprops);
	vk->queue_family = UINT32_MAX;
	for (uint32_t i = 0; i < qcount; i++) {
		if (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
			vk->queue_family = i;
			vk->has_timestamps = qprops[i].timestampValidBits > 0 && vk->props.limits.timestampPeriod > 0.0f;
			if (qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
				break;
		}
	}
	if (vk->queue_family == UINT32_MAX) {
		fprintf(stderr, "bench_micro: no compute queue family found\n");
		return -1;
	}

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
		.queueFamilyIndex = vk->queue_family,
		.queueCount = 1,
		.pQueuePriorities = &prio,
	};
	VkPhysicalDeviceDescriptorBufferFeaturesEXT db_en = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT,
		.descriptorBuffer = VK_TRUE,
	};
	VkPhysicalDeviceBufferDeviceAddressFeatures bda_en = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
		.pNext = vk->has_desc_buffer ? &db_en : NULL,
		.bufferDeviceAddress = bda_feat_q.bufferDeviceAddress ? VK_TRUE : VK_FALSE,
	};
	VkPhysicalDeviceTimelineSemaphoreFeatures ts_en = {
		.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES,
		.pNext = &bda_en,
		.timelineSemaphore = VK_TRUE,
	};
	const char *dev_exts[] = {"VK_EXT_descriptor_buffer"};
	VkDeviceCreateInfo dci = {
		.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
		.pNext = &ts_en,
		.queueCreateInfoCount = 1,
		.pQueueCreateInfos = &qci,
		.enabledExtensionCount = vk->has_desc_buffer ? 1u : 0u,
		.ppEnabledExtensionNames = vk->has_desc_buffer ? dev_exts : NULL,
	};
	if (vk->CreateDevice(vk->phys, &dci, NULL, &vk->device) != VK_SUCCESS) {
		fprintf(stderr, "bench_micro: vkCreateDevice failed\n");
		return -1;
	}

	LOAD_DPROC(vk, DestroyDevice);
	LOAD_DPROC(vk, GetDeviceQueue);
	LOAD_DPROC(vk, QueueSubmit);
	LOAD_DPROC(vk, QueueWaitIdle);
	LOAD_DPROC(vk, DeviceWaitIdle);
	LOAD_DPROC(vk, CreateCommandPool);
	LOAD_DPROC(vk, DestroyCommandPool);
	LOAD_DPROC(vk, AllocateCommandBuffers);
	LOAD_DPROC(vk, FreeCommandBuffers);
	LOAD_DPROC(vk, BeginCommandBuffer);
	LOAD_DPROC(vk, EndCommandBuffer);
	LOAD_DPROC(vk, ResetCommandBuffer);
	LOAD_DPROC(vk, CreateBuffer);
	LOAD_DPROC(vk, DestroyBuffer);
	LOAD_DPROC(vk, GetBufferMemoryRequirements);
	LOAD_DPROC(vk, AllocateMemory);
	LOAD_DPROC(vk, FreeMemory);
	LOAD_DPROC(vk, MapMemory);
	LOAD_DPROC(vk, UnmapMemory);
	LOAD_DPROC(vk, BindBufferMemory);
	LOAD_DPROC(vk, CreateShaderModule);
	LOAD_DPROC(vk, DestroyShaderModule);
	LOAD_DPROC(vk, CreateDescriptorSetLayout);
	LOAD_DPROC(vk, DestroyDescriptorSetLayout);
	LOAD_DPROC(vk, CreatePipelineLayout);
	LOAD_DPROC(vk, DestroyPipelineLayout);
	LOAD_DPROC(vk, CreateComputePipelines);
	LOAD_DPROC(vk, DestroyPipeline);
	LOAD_DPROC(vk, CreateDescriptorPool);
	LOAD_DPROC(vk, DestroyDescriptorPool);
	LOAD_DPROC(vk, AllocateDescriptorSets);
	LOAD_DPROC(vk, UpdateDescriptorSets);
	LOAD_DPROC(vk, CreateSemaphore);
	LOAD_DPROC(vk, DestroySemaphore);
	LOAD_DPROC(vk, WaitSemaphores);
	LOAD_DPROC(vk, CreateFence);
	LOAD_DPROC(vk, DestroyFence);
	LOAD_DPROC(vk, WaitForFences);
	LOAD_DPROC(vk, ResetFences);
	LOAD_DPROC(vk, CreateQueryPool);
	LOAD_DPROC(vk, DestroyQueryPool);
	LOAD_DPROC(vk, GetQueryPoolResults);
	LOAD_DPROC(vk, CmdBindPipeline);
	LOAD_DPROC(vk, CmdBindDescriptorSets);
	LOAD_DPROC(vk, CmdPushConstants);
	LOAD_DPROC(vk, CmdDispatch);
	LOAD_DPROC(vk, CmdResetQueryPool);
	LOAD_DPROC(vk, CmdWriteTimestamp);
	LOAD_DPROC(vk, CmdCopyBuffer);

	if (bda_feat_q.bufferDeviceAddress)
		vk->GetBufferDeviceAddress = (void *)vk->get_dpa(vk->device, "vkGetBufferDeviceAddress");
	if (vk->has_desc_buffer) {
		vk->GetDescriptorSetLayoutSizeEXT =
			(void *)vk->get_dpa(vk->device, "vkGetDescriptorSetLayoutSizeEXT");
		vk->GetDescriptorSetLayoutBindingOffsetEXT =
			(void *)vk->get_dpa(vk->device, "vkGetDescriptorSetLayoutBindingOffsetEXT");
		vk->GetDescriptorEXT = (void *)vk->get_dpa(vk->device, "vkGetDescriptorEXT");
		vk->CmdBindDescriptorBuffersEXT =
			(void *)vk->get_dpa(vk->device, "vkCmdBindDescriptorBuffersEXT");
		vk->CmdSetDescriptorBufferOffsetsEXT =
			(void *)vk->get_dpa(vk->device, "vkCmdSetDescriptorBufferOffsetsEXT");
		if (!vk->GetBufferDeviceAddress || !vk->GetDescriptorSetLayoutSizeEXT ||
		    !vk->GetDescriptorSetLayoutBindingOffsetEXT || !vk->GetDescriptorEXT ||
		    !vk->CmdBindDescriptorBuffersEXT || !vk->CmdSetDescriptorBufferOffsetsEXT) {
			vk->has_desc_buffer = false;
		}
	}

	vk->GetDeviceQueue(vk->device, vk->queue_family, 0, &vk->queue);
	VkCommandPoolCreateInfo cpci = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		.queueFamilyIndex = vk->queue_family,
	};
	if (vk->CreateCommandPool(vk->device, &cpci, NULL, &vk->cmd_pool) != VK_SUCCESS) {
		fprintf(stderr, "bench_micro: vkCreateCommandPool failed\n");
		return -1;
	}
	return 0;
}

static void vk_ctx_destroy(struct vk_ctx *vk)
{
	if (vk->device) {
		if (vk->DeviceWaitIdle)
			vk->DeviceWaitIdle(vk->device);
		if (vk->cmd_pool && vk->DestroyCommandPool)
			vk->DestroyCommandPool(vk->device, vk->cmd_pool, NULL);
		if (vk->DestroyDevice)
			vk->DestroyDevice(vk->device, NULL);
	}
	if (vk->instance && vk->DestroyInstance)
		vk->DestroyInstance(vk->instance, NULL);
	if (vk->lib)
		dlclose(vk->lib);
}

/* ------------------------------------------------------------------------- */
/* Shared pipeline builder for k_spv_cs                                      */
/* ------------------------------------------------------------------------- */

struct cs_pipe {
	VkShaderModule shader;
	VkDescriptorSetLayout dsl;
	VkPipelineLayout layout;
	VkPipeline pipe;
	VkDescriptorPool dpool;
	VkDescriptorSet dset;
	struct gpu_buf out_buf;
};

static int cs_pipe_init(const struct vk_ctx *vk, struct cs_pipe *p)
{
	memset(p, 0, sizeof(*p));
	if (create_buffer(vk, 256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			  0, false, &p->out_buf) != 0)
		return -1;

	VkShaderModuleCreateInfo smci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(k_spv_cs),
		.pCode = k_spv_cs,
	};
	if (vk->CreateShaderModule(vk->device, &smci, NULL, &p->shader) != VK_SUCCESS)
		return -1;

	VkDescriptorSetLayoutBinding b = {
		.binding = 0,
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.descriptorCount = 1,
		.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
	};
	VkDescriptorSetLayoutCreateInfo dslci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.bindingCount = 1,
		.pBindings = &b,
	};
	if (vk->CreateDescriptorSetLayout(vk->device, &dslci, NULL, &p->dsl) != VK_SUCCESS)
		return -1;

	VkPushConstantRange pcr = {
		.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
		.offset = 0,
		.size = sizeof(uint32_t),
	};
	VkPipelineLayoutCreateInfo plci = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1,
		.pSetLayouts = &p->dsl,
		.pushConstantRangeCount = 1,
		.pPushConstantRanges = &pcr,
	};
	if (vk->CreatePipelineLayout(vk->device, &plci, NULL, &p->layout) != VK_SUCCESS)
		return -1;

	VkComputePipelineCreateInfo cpci = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.stage = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_COMPUTE_BIT,
			.module = p->shader,
			.pName = "main",
		},
		.layout = p->layout,
	};
	if (vk->CreateComputePipelines(vk->device, VK_NULL_HANDLE, 1, &cpci, NULL, &p->pipe) != VK_SUCCESS)
		return -1;

	VkDescriptorPoolSize dps = {.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1};
	VkDescriptorPoolCreateInfo dpci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
		.maxSets = 1,
		.poolSizeCount = 1,
		.pPoolSizes = &dps,
	};
	if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &p->dpool) != VK_SUCCESS)
		return -1;

	VkDescriptorSetAllocateInfo dsai = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
		.descriptorPool = p->dpool,
		.descriptorSetCount = 1,
		.pSetLayouts = &p->dsl,
	};
	if (vk->AllocateDescriptorSets(vk->device, &dsai, &p->dset) != VK_SUCCESS)
		return -1;

	VkDescriptorBufferInfo dbi = {.buffer = p->out_buf.buf, .offset = 0, .range = 256};
	VkWriteDescriptorSet wds = {
		.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
		.dstSet = p->dset,
		.dstBinding = 0,
		.descriptorCount = 1,
		.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		.pBufferInfo = &dbi,
	};
	vk->UpdateDescriptorSets(vk->device, 1, &wds, 0, NULL);
	return 0;
}

static void cs_pipe_destroy(const struct vk_ctx *vk, struct cs_pipe *p)
{
	if (p->dpool)
		vk->DestroyDescriptorPool(vk->device, p->dpool, NULL);
	if (p->pipe)
		vk->DestroyPipeline(vk->device, p->pipe, NULL);
	if (p->layout)
		vk->DestroyPipelineLayout(vk->device, p->layout, NULL);
	if (p->dsl)
		vk->DestroyDescriptorSetLayout(vk->device, p->dsl, NULL);
	if (p->shader)
		vk->DestroyShaderModule(vk->device, p->shader, NULL);
	destroy_buffer(vk, &p->out_buf);
}

/* ------------------------------------------------------------------------- */
/* Subtest 1: cs_rate                                                        */
/* ------------------------------------------------------------------------- */

struct cs_rate_res {
	uint32_t iters;
	uint32_t batch;
	double submits_per_sec;
	double total_ms;
	struct stats_summary submit_us;
	struct stats_summary wait_us;
};

static int run_cs_rate_batch(const struct vk_ctx *vk, const struct cs_pipe *p, uint32_t iters,
			     uint32_t batch, struct cs_rate_res *out)
{
	memset(out, 0, sizeof(*out));
	out->iters = iters;
	out->batch = batch;

	VkCommandBuffer cmd = NULL;
	VkCommandBufferAllocateInfo cai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = vk->cmd_pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	if (vk->AllocateCommandBuffers(vk->device, &cai, &cmd) != VK_SUCCESS)
		return -1;
	VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	vk->BeginCommandBuffer(cmd, &cbi);
	vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
	vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->dset, 0, NULL);
	uint32_t val = 0x12345678u;
	vk->CmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(val), &val);
	vk->CmdDispatch(cmd, 1, 1, 1);
	vk->EndCommandBuffer(cmd);

	VkSemaphoreTypeCreateInfo stci = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
		.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
		.initialValue = 0,
	};
	VkSemaphoreCreateInfo sci = {
		.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
		.pNext = &stci,
	};
	VkSemaphore sem = VK_NULL_HANDLE;
	if (vk->CreateSemaphore(vk->device, &sci, NULL, &sem) != VK_SUCCESS) {
		vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
		return -1;
	}

	double *sub_us = calloc(iters, sizeof(double));
	size_t wait_cap = (iters + batch - 1) / batch;
	double *wait_us = calloc(wait_cap ? wait_cap : 1, sizeof(double));
	if (!sub_us || !wait_us) {
		free(sub_us);
		free(wait_us);
		vk->DestroySemaphore(vk->device, sem, NULL);
		vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
		return -1;
	}

	uint64_t seq = 0;
	/* Warmup */
	for (uint32_t w = 0; w < 32; w++) {
		seq++;
		VkTimelineSemaphoreSubmitInfo tsi = {
			.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
			.signalSemaphoreValueCount = 1,
			.pSignalSemaphoreValues = &seq,
		};
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.pNext = &tsi,
			.commandBufferCount = 1,
			.pCommandBuffers = &cmd,
			.signalSemaphoreCount = 1,
			.pSignalSemaphores = &sem,
		};
		if (vk->QueueSubmit(vk->queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS)
			goto err;
	}
	{
		VkSemaphoreWaitInfo swi = {
			.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
			.semaphoreCount = 1,
			.pSemaphores = &sem,
			.pValues = &seq,
		};
		if (vk->WaitSemaphores(vk->device, &swi, 5000000000ULL) != VK_SUCCESS)
			goto err;
	}

	size_t w_idx = 0;
	uint64_t t_start = now_ns();
	for (uint32_t i = 0; i < iters; i++) {
		seq++;
		VkTimelineSemaphoreSubmitInfo tsi = {
			.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
			.signalSemaphoreValueCount = 1,
			.pSignalSemaphoreValues = &seq,
		};
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.pNext = &tsi,
			.commandBufferCount = 1,
			.pCommandBuffers = &cmd,
			.signalSemaphoreCount = 1,
			.pSignalSemaphores = &sem,
		};
		uint64_t ts0 = now_ns();
		VkResult r = vk->QueueSubmit(vk->queue, 1, &si, VK_NULL_HANDLE);
		uint64_t ts1 = now_ns();
		if (r != VK_SUCCESS)
			goto err;
		sub_us[i] = (double)(ts1 - ts0) / 1000.0;

		if (((i + 1) % batch) == 0 || i + 1 == iters) {
			VkSemaphoreWaitInfo swi = {
				.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
				.semaphoreCount = 1,
				.pSemaphores = &sem,
				.pValues = &seq,
			};
			uint64_t tw0 = now_ns();
			r = vk->WaitSemaphores(vk->device, &swi, 10000000000ULL);
			uint64_t tw1 = now_ns();
			if (r != VK_SUCCESS)
				goto err;
			wait_us[w_idx++] = (double)(tw1 - tw0) / 1000.0;
		}
	}
	uint64_t t_end = now_ns();

	out->total_ms = (double)(t_end - t_start) / 1e6;
	out->submits_per_sec = (double)iters / (out->total_ms / 1000.0);
	out->submit_us = compute_stats(sub_us, iters);
	out->wait_us = compute_stats(wait_us, w_idx);

	free(sub_us);
	free(wait_us);
	vk->DestroySemaphore(vk->device, sem, NULL);
	vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	return 0;

err:
	free(sub_us);
	free(wait_us);
	vk->DestroySemaphore(vk->device, sem, NULL);
	vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	return -1;
}

/* ------------------------------------------------------------------------- */
/* Subtest 2: ib_copy                                                        */
/* ------------------------------------------------------------------------- */

struct ib_size_res {
	const char *label;
	uint32_t target_kib;
	uint32_t dispatches;
	uint32_t approx_ib_bytes;
	uint32_t iters;
	struct stats_summary wall_ms;
	bool has_gpu_ms;
	struct stats_summary gpu_ms;
	double effective_mib_s;
};

static int run_ib_size(const struct vk_ctx *vk, const struct cs_pipe *p, const char *label,
		       uint32_t target_kib, uint32_t iters, struct ib_size_res *out)
{
	memset(out, 0, sizeof(*out));
	out->label = label;
	out->target_kib = target_kib;
	out->iters = iters;
	/* Each push-constant + dispatch pair emits ~64 bytes of PM4 IB stream on RADV. */
	uint32_t dispatches = (target_kib * 1024u) / 64u;
	if (dispatches < 16u)
		dispatches = 16u;
	out->dispatches = dispatches;
	out->approx_ib_bytes = dispatches * 64u;

	VkQueryPool qp = VK_NULL_HANDLE;
	if (vk->has_timestamps) {
		VkQueryPoolCreateInfo qpci = {
			.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
			.queryType = VK_QUERY_TYPE_TIMESTAMP,
			.queryCount = 2,
		};
		if (vk->CreateQueryPool(vk->device, &qpci, NULL, &qp) == VK_SUCCESS)
			out->has_gpu_ms = true;
	}

	VkCommandBuffer cmd = NULL;
	VkCommandBufferAllocateInfo cai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = vk->cmd_pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	if (vk->AllocateCommandBuffers(vk->device, &cai, &cmd) != VK_SUCCESS) {
		if (qp)
			vk->DestroyQueryPool(vk->device, qp, NULL);
		return -1;
	}

	VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	vk->BeginCommandBuffer(cmd, &cbi);
	if (qp) {
		vk->CmdResetQueryPool(cmd, qp, 0, 2);
		vk->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
	}
	vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
	vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout, 0, 1, &p->dset, 0, NULL);
	for (uint32_t d = 0; d < dispatches; d++) {
		vk->CmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(d), &d);
		vk->CmdDispatch(cmd, 1, 1, 1);
	}
	if (qp)
		vk->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
	vk->EndCommandBuffer(cmd);

	VkFence fence = VK_NULL_HANDLE;
	VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (vk->CreateFence(vk->device, &fci, NULL, &fence) != VK_SUCCESS) {
		vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
		if (qp)
			vk->DestroyQueryPool(vk->device, qp, NULL);
		return -1;
	}

	double *wall_ms = calloc(iters, sizeof(double));
	double *gpu_ms = out->has_gpu_ms ? calloc(iters, sizeof(double)) : NULL;
	if (!wall_ms || (out->has_gpu_ms && !gpu_ms)) {
		free(wall_ms);
		free(gpu_ms);
		vk->DestroyFence(vk->device, fence, NULL);
		vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
		if (qp)
			vk->DestroyQueryPool(vk->device, qp, NULL);
		return -1;
	}

	/* Warmup */
	for (uint32_t w = 0; w < 4; w++) {
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.commandBufferCount = 1,
			.pCommandBuffers = &cmd,
		};
		if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS ||
		    vk->WaitForFences(vk->device, 1, &fence, VK_TRUE, 10000000000ULL) != VK_SUCCESS)
			goto err;
		vk->ResetFences(vk->device, 1, &fence);
	}

	for (uint32_t i = 0; i < iters; i++) {
		VkSubmitInfo si = {
			.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
			.commandBufferCount = 1,
			.pCommandBuffers = &cmd,
		};
		uint64_t t0 = now_ns();
		VkResult r = vk->QueueSubmit(vk->queue, 1, &si, fence);
		if (r != VK_SUCCESS)
			goto err;
		r = vk->WaitForFences(vk->device, 1, &fence, VK_TRUE, 10000000000ULL);
		uint64_t t1 = now_ns();
		if (r != VK_SUCCESS)
			goto err;
		vk->ResetFences(vk->device, 1, &fence);
		wall_ms[i] = (double)(t1 - t0) / 1e6;
		if (qp && gpu_ms) {
			uint64_t ts[2] = {0, 0};
			if (vk->GetQueryPoolResults(vk->device, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
						    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS &&
			    ts[1] >= ts[0]) {
				gpu_ms[i] = ((double)(ts[1] - ts[0]) * (double)vk->props.limits.timestampPeriod) / 1e6;
			}
		}
	}

	out->wall_ms = compute_stats(wall_ms, iters);
	if (out->has_gpu_ms && gpu_ms)
		out->gpu_ms = compute_stats(gpu_ms, iters);
	double ref_ms = (out->has_gpu_ms && out->gpu_ms.p50 > 0.0) ? out->gpu_ms.p50 : out->wall_ms.p50;
	if (ref_ms > 0.0)
		out->effective_mib_s = ((double)out->approx_ib_bytes / (1024.0 * 1024.0)) / (ref_ms / 1000.0);

	free(wall_ms);
	free(gpu_ms);
	vk->DestroyFence(vk->device, fence, NULL);
	vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	if (qp)
		vk->DestroyQueryPool(vk->device, qp, NULL);
	return 0;

err:
	free(wall_ms);
	free(gpu_ms);
	vk->DestroyFence(vk->device, fence, NULL);
	vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	if (qp)
		vk->DestroyQueryPool(vk->device, qp, NULL);
	return -1;
}

/* ------------------------------------------------------------------------- */
/* Subtest 3: desc_load                                                      */
/* ------------------------------------------------------------------------- */

struct desc_variant_res {
	const char *label;
	bool supported;
	uint32_t iters;
	uint32_t loads_per_dispatch;
	struct stats_summary wall_ms;
	bool has_gpu_ms;
	struct stats_summary gpu_ms;
	double gloads_per_sec;
};

static int run_desc_variant(const struct vk_ctx *vk, const char *label, bool device_local,
			    bool use_desc_buffer, uint32_t iters, struct desc_variant_res *out)
{
	memset(out, 0, sizeof(*out));
	out->label = label;
	out->iters = iters;
	out->loads_per_dispatch = 65536u;
	if (use_desc_buffer && !vk->has_desc_buffer) {
		out->supported = false;
		return 0;
	}
	out->supported = true;

	const VkDeviceSize ubo_size = 1024u * 16u; /* uvec4[1024] = 16 KiB */
	struct gpu_buf ubo = {0}, out_buf = {0}, desc_buf = {0};

	VkFlags ubo_usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VkFlags out_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
	bool need_addr = use_desc_buffer;

	if (device_local) {
		if (create_buffer(vk, ubo_size, ubo_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, need_addr, &ubo) != 0)
			return -1;
	} else {
		if (create_buffer(vk, ubo_size, ubo_usage,
				  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, need_addr, &ubo) != 0)
			return -1;
	}

	if (create_buffer(vk, 256, out_usage,
			  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			  0, need_addr, &out_buf) != 0) {
		destroy_buffer(vk, &ubo);
		return -1;
	}

	uint32_t *seed = malloc((size_t)ubo_size);
	if (!seed) {
		destroy_buffer(vk, &out_buf);
		destroy_buffer(vk, &ubo);
		return -1;
	}
	for (uint32_t i = 0; i < ubo_size / 4u; i++)
		seed[i] = i * 2654435761u + 1u;
	if (ubo.mapped) {
		memcpy(ubo.mapped, seed, (size_t)ubo_size);
	} else if (upload_via_staging(vk, &ubo, seed, ubo_size) != 0) {
		free(seed);
		destroy_buffer(vk, &out_buf);
		destroy_buffer(vk, &ubo);
		return -1;
	}
	free(seed);

	VkShaderModule shader = VK_NULL_HANDLE;
	VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	VkPipeline pipe = VK_NULL_HANDLE;
	VkDescriptorPool dpool = VK_NULL_HANDLE;
	VkDescriptorSet dset = VK_NULL_HANDLE;
	VkQueryPool qp = VK_NULL_HANDLE;
	VkCommandBuffer cmd = NULL;
	VkFence fence = VK_NULL_HANDLE;
	double *wall_ms = NULL, *gpu_ms = NULL;
	int rc = -1;

	VkShaderModuleCreateInfo smci = {
		.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
		.codeSize = sizeof(k_spv_desc),
		.pCode = k_spv_desc,
	};
	if (vk->CreateShaderModule(vk->device, &smci, NULL, &shader) != VK_SUCCESS)
		goto cleanup;

	VkDescriptorSetLayoutBinding bindings[2] = {
		{.binding = 0,
		 .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
		 .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
		{.binding = 1,
		 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
		 .descriptorCount = 1,
		 .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT},
	};
	VkDescriptorSetLayoutCreateInfo dslci = {
		.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
		.flags = use_desc_buffer ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u,
		.bindingCount = 2,
		.pBindings = bindings,
	};
	if (vk->CreateDescriptorSetLayout(vk->device, &dslci, NULL, &dsl) != VK_SUCCESS)
		goto cleanup;

	VkPushConstantRange pcr = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = 8};
	VkPipelineLayoutCreateInfo plci = {
		.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		.setLayoutCount = 1,
		.pSetLayouts = &dsl,
		.pushConstantRangeCount = 1,
		.pPushConstantRanges = &pcr,
	};
	if (vk->CreatePipelineLayout(vk->device, &plci, NULL, &layout) != VK_SUCCESS)
		goto cleanup;

	VkComputePipelineCreateInfo cpci = {
		.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
		.flags = use_desc_buffer ? VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT : 0u,
		.stage = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
			.stage = VK_SHADER_STAGE_COMPUTE_BIT,
			.module = shader,
			.pName = "main",
		},
		.layout = layout,
	};
	if (vk->CreateComputePipelines(vk->device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe) != VK_SUCCESS)
		goto cleanup;

	if (use_desc_buffer) {
		VkDeviceSize layout_size = 0, off0 = 0, off1 = 0;
		vk->GetDescriptorSetLayoutSizeEXT(vk->device, dsl, &layout_size);
		vk->GetDescriptorSetLayoutBindingOffsetEXT(vk->device, dsl, 0, &off0);
		vk->GetDescriptorSetLayoutBindingOffsetEXT(vk->device, dsl, 1, &off1);
		VkDeviceSize align = vk->db_props.descriptorBufferOffsetAlignment;
		if (align < 64)
			align = 64;
		VkDeviceSize buf_sz = ((layout_size + align - 1) / align) * align;
		if (buf_sz < 4096)
			buf_sz = 4096;
		if (create_buffer(vk, buf_sz, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT,
				  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				  0, true, &desc_buf) != 0)
			goto cleanup;

		VkDescriptorAddressInfoEXT ubo_ai = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
			.address = ubo.addr,
			.range = ubo_size,
		};
		VkDescriptorGetInfoEXT ubo_gi = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
			.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			.data = {.pUniformBuffer = &ubo_ai},
		};
		vk->GetDescriptorEXT(vk->device, &ubo_gi, vk->db_props.uniformBufferDescriptorSize,
				     (uint8_t *)desc_buf.mapped + off0);

		VkDescriptorAddressInfoEXT out_ai = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT,
			.address = out_buf.addr,
			.range = 256,
		};
		VkDescriptorGetInfoEXT out_gi = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT,
			.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			.data = {.pStorageBuffer = &out_ai},
		};
		vk->GetDescriptorEXT(vk->device, &out_gi, vk->db_props.storageBufferDescriptorSize,
				     (uint8_t *)desc_buf.mapped + off1);
	} else {
		VkDescriptorPoolSize dps[2] = {
			{.type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .descriptorCount = 1},
			{.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1},
		};
		VkDescriptorPoolCreateInfo dpci = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
			.maxSets = 1,
			.poolSizeCount = 2,
			.pPoolSizes = dps,
		};
		if (vk->CreateDescriptorPool(vk->device, &dpci, NULL, &dpool) != VK_SUCCESS)
			goto cleanup;
		VkDescriptorSetAllocateInfo dsai = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
			.descriptorPool = dpool,
			.descriptorSetCount = 1,
			.pSetLayouts = &dsl,
		};
		if (vk->AllocateDescriptorSets(vk->device, &dsai, &dset) != VK_SUCCESS)
			goto cleanup;
		VkDescriptorBufferInfo bi[2] = {
			{.buffer = ubo.buf, .offset = 0, .range = ubo_size},
			{.buffer = out_buf.buf, .offset = 0, .range = 256},
		};
		VkWriteDescriptorSet wds[2] = {
			{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			 .dstSet = dset,
			 .dstBinding = 0,
			 .descriptorCount = 1,
			 .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
			 .pBufferInfo = &bi[0]},
			{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
			 .dstSet = dset,
			 .dstBinding = 1,
			 .descriptorCount = 1,
			 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
			 .pBufferInfo = &bi[1]},
		};
		vk->UpdateDescriptorSets(vk->device, 2, wds, 0, NULL);
	}

	if (vk->has_timestamps) {
		VkQueryPoolCreateInfo qpci = {
			.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
			.queryType = VK_QUERY_TYPE_TIMESTAMP,
			.queryCount = 2,
		};
		if (vk->CreateQueryPool(vk->device, &qpci, NULL, &qp) == VK_SUCCESS)
			out->has_gpu_ms = true;
	}

	VkCommandBufferAllocateInfo cai = {
		.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		.commandPool = vk->cmd_pool,
		.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		.commandBufferCount = 1,
	};
	if (vk->AllocateCommandBuffers(vk->device, &cai, &cmd) != VK_SUCCESS)
		goto cleanup;

	VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	vk->BeginCommandBuffer(cmd, &cbi);
	if (qp) {
		vk->CmdResetQueryPool(cmd, qp, 0, 2);
		vk->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
	}
	vk->CmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
	if (use_desc_buffer) {
		VkDescriptorBufferBindingInfoEXT bbi = {
			.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT,
			.address = desc_buf.addr,
			.usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT,
		};
		uint32_t buf_idx = 0;
		VkDeviceSize buf_off = 0;
		vk->CmdBindDescriptorBuffersEXT(cmd, 1, &bbi);
		vk->CmdSetDescriptorBufferOffsetsEXT(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &buf_idx,
						     &buf_off);
	} else {
		vk->CmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &dset, 0, NULL);
	}
	uint32_t pc[2] = {out->loads_per_dispatch, 17u};
	vk->CmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), pc);
	vk->CmdDispatch(cmd, 16, 1, 1);
	if (qp)
		vk->CmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
	vk->EndCommandBuffer(cmd);

	VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (vk->CreateFence(vk->device, &fci, NULL, &fence) != VK_SUCCESS)
		goto cleanup;

	wall_ms = calloc(iters, sizeof(double));
	gpu_ms = out->has_gpu_ms ? calloc(iters, sizeof(double)) : NULL;
	if (!wall_ms || (out->has_gpu_ms && !gpu_ms))
		goto cleanup;

	for (uint32_t w = 0; w < 4; w++) {
		VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
		if (vk->QueueSubmit(vk->queue, 1, &si, fence) != VK_SUCCESS ||
		    vk->WaitForFences(vk->device, 1, &fence, VK_TRUE, 10000000000ULL) != VK_SUCCESS)
			goto cleanup;
		vk->ResetFences(vk->device, 1, &fence);
	}

	for (uint32_t i = 0; i < iters; i++) {
		VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
		uint64_t t0 = now_ns();
		VkResult r = vk->QueueSubmit(vk->queue, 1, &si, fence);
		if (r != VK_SUCCESS)
			goto cleanup;
		r = vk->WaitForFences(vk->device, 1, &fence, VK_TRUE, 10000000000ULL);
		uint64_t t1 = now_ns();
		if (r != VK_SUCCESS)
			goto cleanup;
		vk->ResetFences(vk->device, 1, &fence);
		wall_ms[i] = (double)(t1 - t0) / 1e6;
		if (qp && gpu_ms) {
			uint64_t ts[2] = {0, 0};
			if (vk->GetQueryPoolResults(vk->device, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
						    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS &&
			    ts[1] >= ts[0]) {
				gpu_ms[i] = ((double)(ts[1] - ts[0]) * (double)vk->props.limits.timestampPeriod) / 1e6;
			}
		}
	}

	out->wall_ms = compute_stats(wall_ms, iters);
	if (out->has_gpu_ms && gpu_ms)
		out->gpu_ms = compute_stats(gpu_ms, iters);
	double ref_ms = (out->has_gpu_ms && out->gpu_ms.p50 > 0.0) ? out->gpu_ms.p50 : out->wall_ms.p50;
	if (ref_ms > 0.0)
		out->gloads_per_sec = ((double)out->loads_per_dispatch * 16.0 / 1e9) / (ref_ms / 1000.0);
	rc = 0;

cleanup:
	free(wall_ms);
	free(gpu_ms);
	if (fence)
		vk->DestroyFence(vk->device, fence, NULL);
	if (cmd)
		vk->FreeCommandBuffers(vk->device, vk->cmd_pool, 1, &cmd);
	if (qp)
		vk->DestroyQueryPool(vk->device, qp, NULL);
	if (dpool)
		vk->DestroyDescriptorPool(vk->device, dpool, NULL);
	if (pipe)
		vk->DestroyPipeline(vk->device, pipe, NULL);
	if (layout)
		vk->DestroyPipelineLayout(vk->device, layout, NULL);
	if (dsl)
		vk->DestroyDescriptorSetLayout(vk->device, dsl, NULL);
	if (shader)
		vk->DestroyShaderModule(vk->device, shader, NULL);
	destroy_buffer(vk, &desc_buf);
	destroy_buffer(vk, &out_buf);
	destroy_buffer(vk, &ubo);
	return rc;
}

/* ------------------------------------------------------------------------- */
/* Output & CLI                                                              */
/* ------------------------------------------------------------------------- */

static void print_json_escaped(const char *s)
{
	putchar('"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\')
			printf("\\%c", *p);
		else if (*p >= 0x20 && *p < 0x7f)
			putchar(*p);
	}
	putchar('"');
}

static void print_stats_json(const struct stats_summary *s)
{
	printf("{\"min\":%.3f,\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f,\"mean\":%.3f}",
	       s->min, s->p50, s->p99, s->max, s->mean);
}

static void usage(const char *argv0)
{
	printf("Usage: %s [--test cs_rate|ib_copy|desc_load|all] [--iters N] [--batch N] [--json]\n"
	       "\n"
	       "Headless Vulkan 1.2 synthetic RADV microbenchmark.\n"
	       "\n"
	       "Options:\n"
	       "  --test NAME   subtest to run: cs_rate, ib_copy, desc_load, or all (default: all)\n"
	       "  --iters N     override iteration count for the selected subtest(s)\n"
	       "  --batch N     batch size for cs_rate (default: runs both 1 and 16)\n"
	       "  --json        emit machine-readable JSON to stdout\n"
	       "  -h, --help    show this help\n",
	       argv0);
}

static int parse_pos_u32(const char *s, uint32_t *out)
{
	if (!s || s[0] < '0' || s[0] > '9')
		return -1;
	char *end = NULL;
	errno = 0;
	unsigned long v = strtoul(s, &end, 10);
	if (errno != 0 || !end || *end != '\0' || v == 0 || v > 10000000UL)
		return -1;
	*out = (uint32_t)v;
	return 0;
}

int main(int argc, char **argv)
{
	enum { TEST_CS = 1u << 0, TEST_IB = 1u << 1, TEST_DESC = 1u << 2 };
	uint32_t tests = TEST_CS | TEST_IB | TEST_DESC;
	uint32_t iters_override = 0;
	uint32_t batch_override = 0;
	bool as_json = false;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--test") == 0 && i + 1 < argc) {
			const char *t = argv[++i];
			if (strcmp(t, "cs_rate") == 0)
				tests = TEST_CS;
			else if (strcmp(t, "ib_copy") == 0)
				tests = TEST_IB;
			else if (strcmp(t, "desc_load") == 0)
				tests = TEST_DESC;
			else if (strcmp(t, "all") == 0)
				tests = TEST_CS | TEST_IB | TEST_DESC;
			else {
				fprintf(stderr, "bench_micro: unknown --test '%s'\n", t);
				return 2;
			}
		} else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
			if (parse_pos_u32(argv[++i], &iters_override) != 0) {
				fprintf(stderr, "bench_micro: invalid --iters '%s'\n", argv[i]);
				return 2;
			}
		} else if (strcmp(argv[i], "--batch") == 0 && i + 1 < argc) {
			if (parse_pos_u32(argv[++i], &batch_override) != 0) {
				fprintf(stderr, "bench_micro: invalid --batch '%s'\n", argv[i]);
				return 2;
			}
		} else if (strcmp(argv[i], "--json") == 0) {
			as_json = true;
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	struct vk_ctx vk;
	if (vk_ctx_init(&vk) != 0) {
		vk_ctx_destroy(&vk);
		return 1;
	}

	struct cs_pipe pipe;
	bool need_cs_pipe = (tests & (TEST_CS | TEST_IB)) != 0;
	if (need_cs_pipe && cs_pipe_init(&vk, &pipe) != 0) {
		fprintf(stderr, "bench_micro: failed to initialize compute pipeline\n");
		cs_pipe_destroy(&vk, &pipe);
		vk_ctx_destroy(&vk);
		return 1;
	}

	struct cs_rate_res cs_res[2];
	size_t n_cs = 0;
	if (tests & TEST_CS) {
		uint32_t cs_iters = iters_override ? iters_override : 10000u;
		uint32_t batches[2] = {batch_override ? batch_override : 1u, 16u};
		size_t nb = batch_override ? 1u : 2u;
		for (size_t b = 0; b < nb; b++) {
			if (run_cs_rate_batch(&vk, &pipe, cs_iters, batches[b], &cs_res[n_cs]) != 0) {
				fprintf(stderr, "bench_micro: cs_rate batch=%u failed\n", batches[b]);
				cs_pipe_destroy(&vk, &pipe);
				vk_ctx_destroy(&vk);
				return 1;
			}
			n_cs++;
		}
	}

	struct ib_size_res ib_res[3];
	size_t n_ib = 0;
	if (tests & TEST_IB) {
		uint32_t ib_iters = iters_override ? iters_override : 200u;
		static const struct {
			const char *label;
			uint32_t kib;
		} sizes[3] = {{"4k", 4u}, {"64k", 64u}, {"512k", 512u}};
		for (size_t s = 0; s < 3; s++) {
			if (run_ib_size(&vk, &pipe, sizes[s].label, sizes[s].kib, ib_iters, &ib_res[n_ib]) != 0) {
				fprintf(stderr, "bench_micro: ib_copy %s failed\n", sizes[s].label);
				cs_pipe_destroy(&vk, &pipe);
				vk_ctx_destroy(&vk);
				return 1;
			}
			n_ib++;
		}
	}

	if (need_cs_pipe)
		cs_pipe_destroy(&vk, &pipe);

	struct desc_variant_res desc_res[4];
	size_t n_desc = 0;
	if (tests & TEST_DESC) {
		uint32_t desc_iters = iters_override ? iters_override : 200u;
		static const struct {
			const char *label;
			bool dev_local;
			bool desc_buf;
		} variants[4] = {
			{"host_visible_set", false, false},
			{"device_local_set", true, false},
			{"host_visible_desc_buffer", false, true},
			{"device_local_desc_buffer", true, true},
		};
		for (size_t v = 0; v < 4; v++) {
			if (run_desc_variant(&vk, variants[v].label, variants[v].dev_local,
					     variants[v].desc_buf, desc_iters, &desc_res[n_desc]) != 0) {
				fprintf(stderr, "bench_micro: desc_load %s failed\n", variants[v].label);
				vk_ctx_destroy(&vk);
				return 1;
			}
			n_desc++;
		}
	}

	if (as_json) {
		printf("{\"ok\":true,\"device\":{\"name\":");
		print_json_escaped(vk.props.deviceName);
		printf(",\"vendor_id\":\"0x%04x\",\"device_id\":\"0x%04x\",\"driver\":",
		       vk.props.vendorID, vk.props.deviceID);
		print_json_escaped(vk.vk12_props.driverName);
		printf(",\"driver_info\":");
		print_json_escaped(vk.vk12_props.driverInfo);
		printf(",\"descriptor_buffer\":%s,\"timestamps\":%s}",
		       vk.has_desc_buffer ? "true" : "false",
		       vk.has_timestamps ? "true" : "false");

		if (n_cs > 0) {
			printf(",\"cs_rate\":[");
			for (size_t i = 0; i < n_cs; i++) {
				const struct cs_rate_res *r = &cs_res[i];
				printf("%s{\"batch\":%u,\"iters\":%u,\"total_ms\":%.3f,"
				       "\"submits_per_sec\":%.1f,\"submit_us\":",
				       i ? "," : "", r->batch, r->iters, r->total_ms, r->submits_per_sec);
				print_stats_json(&r->submit_us);
				printf(",\"wait_us\":");
				print_stats_json(&r->wait_us);
				printf("}");
			}
			printf("]");
		}
		if (n_ib > 0) {
			printf(",\"ib_copy\":[");
			for (size_t i = 0; i < n_ib; i++) {
				const struct ib_size_res *r = &ib_res[i];
				printf("%s{\"size\":\"%s\",\"target_kib\":%u,\"dispatches\":%u,"
				       "\"approx_ib_bytes\":%u,\"iters\":%u,\"effective_mib_s\":%.2f,"
				       "\"wall_ms\":",
				       i ? "," : "", r->label, r->target_kib, r->dispatches,
				       r->approx_ib_bytes, r->iters, r->effective_mib_s);
				print_stats_json(&r->wall_ms);
				if (r->has_gpu_ms) {
					printf(",\"gpu_ms\":");
					print_stats_json(&r->gpu_ms);
				} else {
					printf(",\"gpu_ms\":null");
				}
				printf("}");
			}
			printf("]");
		}
		if (n_desc > 0) {
			printf(",\"desc_load\":[");
			for (size_t i = 0; i < n_desc; i++) {
				const struct desc_variant_res *r = &desc_res[i];
				printf("%s{\"variant\":\"%s\",\"supported\":%s,\"iters\":%u,"
				       "\"loads_per_dispatch\":%u,\"gloads_per_sec\":%.3f",
				       i ? "," : "", r->label, r->supported ? "true" : "false",
				       r->iters, r->loads_per_dispatch, r->gloads_per_sec);
				if (r->supported) {
					printf(",\"wall_ms\":");
					print_stats_json(&r->wall_ms);
					if (r->has_gpu_ms) {
						printf(",\"gpu_ms\":");
						print_stats_json(&r->gpu_ms);
					} else {
						printf(",\"gpu_ms\":null");
					}
				}
				printf("}");
			}
			printf("]");
		}
		printf("}\n");
	} else {
		printf("Device: %s (%04x:%04x) | Driver: %s (%s)\n",
		       vk.props.deviceName, vk.props.vendorID, vk.props.deviceID,
		       vk.vk12_props.driverName, vk.vk12_props.driverInfo);
		if (n_cs > 0) {
			printf("\n[cs_rate]\n");
			for (size_t i = 0; i < n_cs; i++) {
				const struct cs_rate_res *r = &cs_res[i];
				printf("  batch=%-2u iters=%-6u %8.1f submits/s | submit p50/p99=%.1f/%.1f us | wait p50/p99=%.1f/%.1f us\n",
				       r->batch, r->iters, r->submits_per_sec,
				       r->submit_us.p50, r->submit_us.p99,
				       r->wait_us.p50, r->wait_us.p99);
			}
		}
		if (n_ib > 0) {
			printf("\n[ib_copy]\n");
			for (size_t i = 0; i < n_ib; i++) {
				const struct ib_size_res *r = &ib_res[i];
				printf("  size=%-4s (~%6u B, %4u dispatches) | wall p50/p99=%.3f/%.3f ms",
				       r->label, r->approx_ib_bytes, r->dispatches,
				       r->wall_ms.p50, r->wall_ms.p99);
				if (r->has_gpu_ms)
					printf(" | gpu p50/p99=%.3f/%.3f ms", r->gpu_ms.p50, r->gpu_ms.p99);
				printf(" | eff=%.1f MiB/s\n", r->effective_mib_s);
			}
		}
		if (n_desc > 0) {
			printf("\n[desc_load]\n");
			for (size_t i = 0; i < n_desc; i++) {
				const struct desc_variant_res *r = &desc_res[i];
				if (!r->supported) {
					printf("  %-26s unsupported\n", r->label);
					continue;
				}
				printf("  %-26s | wall p50/p99=%.3f/%.3f ms",
				       r->label, r->wall_ms.p50, r->wall_ms.p99);
				if (r->has_gpu_ms)
					printf(" | gpu p50/p99=%.3f/%.3f ms", r->gpu_ms.p50, r->gpu_ms.p99);
				printf(" | %.3f Gloads/s\n", r->gloads_per_sec);
			}
		}
	}

	vk_ctx_destroy(&vk);
	return 0;
}
