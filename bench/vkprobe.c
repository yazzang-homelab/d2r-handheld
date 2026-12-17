// Reports what the on-device PowerVR Vulkan driver actually exposes: API version, limits,
// memory heaps, compressed-format support, and whether a display can be driven without a window system.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

static int has_ext(const VkExtensionProperties *e, uint32_t n, const char *name) {
	for (uint32_t i = 0; i < n; i++)
		if (strcmp(e[i].extensionName, name) == 0) return 1;
	return 0;
}

int main(void) {
	// The device ships a Vulkan 1.0-era loader that does not export vkEnumerateInstanceVersion, so look it up.
	uint32_t inst_ver = VK_API_VERSION_1_0;
	PFN_vkEnumerateInstanceVersion enumerate_version =
		(PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
	if (enumerate_version) enumerate_version(&inst_ver);
	printf("instance_version=%u.%u.%u (vkEnumerateInstanceVersion %s)\n", VK_VERSION_MAJOR(inst_ver),
		   VK_VERSION_MINOR(inst_ver), VK_VERSION_PATCH(inst_ver), enumerate_version ? "present" : "absent");

	uint32_t n_iext = 0;
	vkEnumerateInstanceExtensionProperties(NULL, &n_iext, NULL);
	VkExtensionProperties *iext = calloc(n_iext ? n_iext : 1, sizeof *iext);
	vkEnumerateInstanceExtensionProperties(NULL, &n_iext, iext);
	printf("instance_extensions=%u:", n_iext);
	for (uint32_t i = 0; i < n_iext; i++) printf(" %s", iext[i].extensionName);
	printf("\n");

	const char *want[2];
	uint32_t n_want = 0;
	if (has_ext(iext, n_iext, "VK_KHR_surface")) want[n_want++] = "VK_KHR_surface";
	if (has_ext(iext, n_iext, "VK_KHR_display")) want[n_want++] = "VK_KHR_display";

	VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_0};
	VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
								.pApplicationInfo = &app,
								.enabledExtensionCount = n_want,
								.ppEnabledExtensionNames = want};
	VkInstance inst;
	VkResult r = vkCreateInstance(&ici, NULL, &inst);
	if (r != VK_SUCCESS) {
		printf("vkCreateInstance failed: %d\n", r);
		return 1;
	}

	uint32_t n_dev = 0;
	vkEnumeratePhysicalDevices(inst, &n_dev, NULL);
	printf("physical_devices=%u\n", n_dev);
	if (n_dev == 0) return 1;
	VkPhysicalDevice *devs = calloc(n_dev, sizeof *devs);
	vkEnumeratePhysicalDevices(inst, &n_dev, devs);

	for (uint32_t d = 0; d < n_dev; d++) {
		VkPhysicalDeviceProperties p;
		vkGetPhysicalDeviceProperties(devs[d], &p);
		printf("device[%u] name=\"%s\" api=%u.%u.%u driver=0x%08x vendor=0x%04x type=%d\n", d, p.deviceName,
			   VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion),
			   p.driverVersion, p.vendorID, p.deviceType);
		printf("  limits: maxImageDimension2D=%u maxColorAttachments=%u maxBoundDescriptorSets=%u "
			   "maxPerStageDescriptorSamplers=%u maxUniformBufferRange=%u maxDrawIndexedIndexValue=%u\n",
			   p.limits.maxImageDimension2D, p.limits.maxColorAttachments, p.limits.maxBoundDescriptorSets,
			   p.limits.maxPerStageDescriptorSamplers, p.limits.maxUniformBufferRange,
			   p.limits.maxDrawIndexedIndexValue);

		VkPhysicalDeviceFeatures f;
		vkGetPhysicalDeviceFeatures(devs[d], &f);
		printf("  features: astc_ldr=%u etc2=%u bc=%u geometryShader=%u tessellation=%u independentBlend=%u "
			   "multiDrawIndirect=%u samplerAnisotropy=%u depthClamp=%u fullDrawIndexUint32=%u\n",
			   f.textureCompressionASTC_LDR, f.textureCompressionETC2, f.textureCompressionBC, f.geometryShader,
			   f.tessellationShader, f.independentBlend, f.multiDrawIndirect, f.samplerAnisotropy, f.depthClamp,
			   f.fullDrawIndexUint32);

		VkPhysicalDeviceMemoryProperties m;
		vkGetPhysicalDeviceMemoryProperties(devs[d], &m);
		for (uint32_t i = 0; i < m.memoryHeapCount; i++)
			printf("  heap[%u] size_mb=%llu flags=0x%x\n", i, (unsigned long long)(m.memoryHeaps[i].size >> 20),
				   m.memoryHeaps[i].flags);

		uint32_t n_ext = 0;
		vkEnumerateDeviceExtensionProperties(devs[d], NULL, &n_ext, NULL);
		VkExtensionProperties *ext = calloc(n_ext ? n_ext : 1, sizeof *ext);
		vkEnumerateDeviceExtensionProperties(devs[d], NULL, &n_ext, ext);
		printf("  device_extensions=%u swapchain=%d\n", n_ext, has_ext(ext, n_ext, "VK_KHR_swapchain"));
		free(ext);

		if (n_want == 2) {
			uint32_t n_disp = 0;
			r = vkGetPhysicalDeviceDisplayPropertiesKHR(devs[d], &n_disp, NULL);
			printf("  khr_display: result=%d displays=%u\n", r, n_disp);
			VkDisplayPropertiesKHR *dp = calloc(n_disp ? n_disp : 1, sizeof *dp);
			vkGetPhysicalDeviceDisplayPropertiesKHR(devs[d], &n_disp, dp);
			for (uint32_t i = 0; i < n_disp; i++)
				printf("    display[%u] \"%s\" %ux%u\n", i, dp[i].displayName ? dp[i].displayName : "?",
					   dp[i].physicalResolution.width, dp[i].physicalResolution.height);
			free(dp);
		} else {
			printf("  khr_display: not exposed by the instance\n");
		}
	}
	vkDestroyInstance(inst, NULL);
	return 0;
}
