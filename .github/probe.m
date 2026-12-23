// What the runner's GPU can do (not merged): families, linear textures over a file mapping, and a Vulkan driver's
// extensions and features. Usage: probe | probe DRIVER.dylib
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#import <Metal/Metal.h>
#include <vulkan/vulkan.h>

static void metal(void) {
	id<MTLDevice> d = MTLCreateSystemDefaultDevice();
	printf("device %s, unified %d, argument buffers tier %ld, max buffer %lu MiB, read-write textures tier %ld\n", d.name.UTF8String,
	       d.hasUnifiedMemory, (long)d.argumentBuffersSupport + 1, (unsigned long)(d.maxBufferLength >> 20), (long)d.readWriteTextureSupport);
	printf("families:");
	for (int i = 1; i <= 10; i++) if ([d supportsFamily:(MTLGPUFamily)(1000 + i)]) printf(" Apple%d", i);
	if ([d supportsFamily:MTLGPUFamilyMac2]) printf(" Mac2");
	if ([d supportsFamily:(MTLGPUFamily)5001]) printf(" Metal3");
	if ([d supportsFamily:(MTLGPUFamily)5002]) printf(" Metal4");
	printf("\n");
	struct { const char *n; MTLPixelFormat f; } fs[] = {{"BGRA8", MTLPixelFormatBGRA8Unorm}, {"BGRA8_sRGB", MTLPixelFormatBGRA8Unorm_sRGB},
	    {"RGBA8", MTLPixelFormatRGBA8Unorm}, {"RGB10A2", MTLPixelFormatRGB10A2Unorm}, {"RGBA16F", MTLPixelFormatRGBA16Float}, {"R8", MTLPixelFormatR8Unorm}};
	for (size_t i = 0; i < sizeof fs / sizeof *fs; i++)
		printf("linear alignment %s %lu\n", fs[i].n, (unsigned long)[d minimumLinearTextureAlignmentForPixelFormat:fs[i].f]);
	char path[] = "/tmp/probe.XXXXXX";
	int fd = mkstemp(path);
	size_t pitch = 512, h = 40, len = 32768;
	ftruncate(fd, (off_t)len);
	uint8_t *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	for (int k = 0; k < 4; k++) {
		id<MTLBuffer> b = [d newBufferWithBytesNoCopy:p length:len options:MTLResourceStorageModeShared deallocator:nil];
		MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:k & 1 ? MTLPixelFormatBGRA8Unorm_sRGB : MTLPixelFormatBGRA8Unorm width:100 height:h mipmapped:NO];
		td.storageMode = MTLStorageModeShared;
		td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | (k & 2 ? MTLTextureUsageShaderWrite : 0);
		id<MTLTexture> t = [b newTextureWithDescriptor:td offset:0 bytesPerRow:pitch];
		id<MTLTexture> v = [t newTextureViewWithPixelFormat:k & 1 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatBGRA8Unorm_sRGB];
		id<MTLCommandQueue> q = [d newCommandQueue];
		id<MTLCommandBuffer> cb = [q commandBuffer];
		MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
		rp.colorAttachments[0].texture = t;
		rp.colorAttachments[0].loadAction = MTLLoadActionClear;
		rp.colorAttachments[0].storeAction = MTLStoreActionStore;
		rp.colorAttachments[0].clearColor = MTLClearColorMake(0.25, 0.5, 1, 1);
		[[cb renderCommandEncoderWithDescriptor:rp] endEncoding];
		[cb commit];
		[cb waitUntilCompleted];
		uint8_t *e = p + pitch * (h - 1) + 4 * 99;
		printf("file-backed linear target srgb %d write %d: texture %s view %s, last pixel %d %d %d, status %ld\n", k & 1, k >> 1, t ? "ok" : "NONE",
		       v ? "ok" : "NONE", e[0], e[1], e[2], (long)cb.status);
	}
	unlink(path);
}

#define F(n) PFN_##n n = (PFN_##n)gipa(inst, #n)
static int vulkan(const char *lib) {
	void *h = dlopen(lib, RTLD_NOW);
	if (!h) { printf("%s\n", dlerror()); return 1; }
	PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
	printf("exports vkCmdDraw %d, vkSetMTLTextureMVK %d\n", dlsym(h, "vkCmdDraw") != NULL, dlsym(h, "vkSetMTLTextureMVK") != NULL);
	VkInstance inst = NULL;
	F(vkEnumerateInstanceExtensionProperties);
	F(vkCreateInstance);
	uint32_t n = 0;
	vkEnumerateInstanceExtensionProperties(NULL, &n, NULL);
	VkExtensionProperties *x = calloc(n, sizeof *x);
	vkEnumerateInstanceExtensionProperties(NULL, &n, x);
	printf("instance extensions:");
	for (uint32_t i = 0; i < n; i++) printf(" %s", x[i].extensionName);
	printf("\n");
	VkApplicationInfo ai = {VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
	VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
	VkResult r = vkCreateInstance(&ci, NULL, &inst);
	if (r) { printf("vkCreateInstance %d\n", r); return 1; }
	F(vkEnumeratePhysicalDevices);
	F(vkGetPhysicalDeviceProperties2);
	F(vkGetPhysicalDeviceFeatures2);
	F(vkEnumerateDeviceExtensionProperties);
	F(vkGetPhysicalDeviceQueueFamilyProperties);
	F(vkGetPhysicalDeviceMemoryProperties);
	F(vkGetPhysicalDeviceFormatProperties);
	VkPhysicalDevice pd;
	n = 1;
	r = vkEnumeratePhysicalDevices(inst, &n, &pd);
	if ((r && r != VK_INCOMPLETE) || !n) { printf("vkEnumeratePhysicalDevices %d, %u devices\n", r, n); return 1; }
	VkPhysicalDeviceDriverProperties dp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
	VkPhysicalDeviceProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &dp};
	vkGetPhysicalDeviceProperties2(pd, &p);
	printf("%s, %s %s, Vulkan %u.%u.%u, sampled images per stage %u, bound sets %u, push constants %u\n", p.properties.deviceName, dp.driverName,
	       dp.driverInfo, VK_API_VERSION_MAJOR(p.properties.apiVersion), VK_API_VERSION_MINOR(p.properties.apiVersion),
	       VK_API_VERSION_PATCH(p.properties.apiVersion), p.properties.limits.maxPerStageDescriptorSampledImages,
	       p.properties.limits.maxBoundDescriptorSets, p.properties.limits.maxPushConstantsSize);
	n = 0;
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
	x = calloc(n, sizeof *x);
	vkEnumerateDeviceExtensionProperties(pd, NULL, &n, x);
	printf("%u device extensions:", n);
	for (uint32_t i = 0; i < n; i++) printf(" %s", x[i].extensionName);
	printf("\n");
	VkPhysicalDeviceRobustness2FeaturesEXT rb = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT};
	VkPhysicalDeviceFeatures2 f = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &rb};
	vkGetPhysicalDeviceFeatures2(pd, &f);
	printf("nullDescriptor %d, robustBufferAccess2 %d, geometry %d, tessellation %d, logicOp %d, wideLines %d, fillModeNonSolid %d\n", rb.nullDescriptor,
	       rb.robustBufferAccess2, f.features.geometryShader, f.features.tessellationShader, f.features.logicOp, f.features.wideLines,
	       f.features.fillModeNonSolid);
	VkQueueFamilyProperties qf[8];
	n = 8;
	vkGetPhysicalDeviceQueueFamilyProperties(pd, &n, qf);
	for (uint32_t i = 0; i < n; i++) printf("queue family %u: flags %x, %u queues\n", i, qf[i].queueFlags, qf[i].queueCount);
	VkPhysicalDeviceMemoryProperties mp;
	vkGetPhysicalDeviceMemoryProperties(pd, &mp);
	for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
		printf("memory type %u: flags %x, heap %u (%llu MiB)\n", i, mp.memoryTypes[i].propertyFlags, mp.memoryTypes[i].heapIndex,
		       (unsigned long long)(mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >> 20));
	VkFormat ff[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
	for (size_t i = 0; i < sizeof ff / sizeof *ff; i++) {
		VkFormatProperties fp;
		vkGetPhysicalDeviceFormatProperties(pd, ff[i], &fp);
		printf("format %d: linear %x optimal %x buffer %x\n", ff[i], fp.linearTilingFeatures, fp.optimalTilingFeatures, fp.bufferFeatures);
	}
	return 0;
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) return vulkan(argv[1]);
	@autoreleasepool { metal(); }
	return 0;
}
