// SPDX-License-Identifier: GPL-2.0-only
/*
 * Small surface-less Vulkan 1.0 draw/readback test for the Quest 1 Adreno 540.
 * The host-selftest option permits running the same rendering checks on a
 * non-Quest Vulkan implementation such as Mesa lavapipe.
 */
#define _POSIX_C_SOURCE 200809L

#include <vulkan/vulkan.h>

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define IMAGE_WIDTH 73u
#define IMAGE_HEIGHT 53u
#define FENCE_TIMEOUT_NS (10ULL * 1000ULL * 1000ULL * 1000ULL)
#define QUALCOMM_VENDOR_ID 0x5143u

struct buffer_resource {
	VkBuffer buffer;
	VkDeviceMemory memory;
	bool coherent;
};

static const uint8_t palette[6][4] = {
	{ 255, 0, 0, 255 },
	{ 0, 255, 0, 255 },
	{ 0, 0, 255, 255 },
	{ 255, 255, 0, 255 },
	{ 255, 0, 255, 255 },
	{ 0, 255, 255, 255 },
};

static const char *vk_result_name(VkResult result)
{
	switch (result) {
	case VK_SUCCESS:
		return "VK_SUCCESS";
	case VK_NOT_READY:
		return "VK_NOT_READY";
	case VK_INCOMPLETE:
		return "VK_INCOMPLETE";
	case VK_TIMEOUT:
		return "VK_TIMEOUT";
	case VK_ERROR_OUT_OF_HOST_MEMORY:
		return "VK_ERROR_OUT_OF_HOST_MEMORY";
	case VK_ERROR_OUT_OF_DEVICE_MEMORY:
		return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
	case VK_ERROR_INITIALIZATION_FAILED:
		return "VK_ERROR_INITIALIZATION_FAILED";
	case VK_ERROR_DEVICE_LOST:
		return "VK_ERROR_DEVICE_LOST";
	case VK_ERROR_INCOMPATIBLE_DRIVER:
		return "VK_ERROR_INCOMPATIBLE_DRIVER";
	case VK_ERROR_EXTENSION_NOT_PRESENT:
		return "VK_ERROR_EXTENSION_NOT_PRESENT";
	default:
		return "VkResult";
	}
}

static int check_vk(VkResult result, const char *operation)
{
	if (result == VK_SUCCESS)
		return 0;

	fprintf(stderr, "%s failed: %s (%d)\n", operation,
		vk_result_name(result), result);
	return -1;
}

static int load_spirv(const char *path, uint32_t **words, size_t *word_count)
{
	FILE *file;
	long length;
	uint32_t *data;

	file = fopen(path, "rb");
	if (!file) {
		fprintf(stderr, "cannot open shader %s: %s\n", path, strerror(errno));
		return -1;
	}
	if (fseek(file, 0, SEEK_END) != 0 || (length = ftell(file)) <= 0 ||
	    fseek(file, 0, SEEK_SET) != 0) {
		fprintf(stderr, "cannot read shader size: %s\n", path);
		fclose(file);
		return -1;
	}
	if ((length % (long)sizeof(uint32_t)) != 0) {
		fprintf(stderr, "shader size is not a multiple of four: %s\n", path);
		fclose(file);
		return -1;
	}

	data = malloc((size_t)length);
	if (!data) {
		fprintf(stderr, "out of memory reading shader %s\n", path);
		fclose(file);
		return -1;
	}
	if (fread(data, 1, (size_t)length, file) != (size_t)length) {
		fprintf(stderr, "short read from shader %s\n", path);
		free(data);
		fclose(file);
		return -1;
	}
	fclose(file);

	if (data[0] != 0x07230203u) {
		fprintf(stderr, "shader is not little-endian SPIR-V: %s\n", path);
		free(data);
		return -1;
	}

	*words = data;
	*word_count = (size_t)length / sizeof(uint32_t);
	return 0;
}

static bool is_target_device(const VkPhysicalDeviceProperties *properties)
{
	return properties->vendorID == QUALCOMM_VENDOR_ID &&
	       properties->deviceID == 0x05040001 &&
	       properties->deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU;
}

static bool has_graphics_queue(VkPhysicalDevice physical_device,
			       uint32_t *queue_family_index)
{
	VkQueueFamilyProperties *families;
	uint32_t family_count = 0;
	uint32_t i;

	vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
						 NULL);
	if (family_count == 0)
		return false;

	families = calloc(family_count, sizeof(*families));
	if (!families)
		return false;
	vkGetPhysicalDeviceQueueFamilyProperties(physical_device, &family_count,
						 families);

	for (i = 0; i < family_count; i++) {
		if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
		    families[i].queueCount > 0) {
			*queue_family_index = i;
			free(families);
			return true;
		}
	}

	free(families);
	return false;
}

static bool select_physical_device(VkInstance instance, bool host_selftest,
				   VkPhysicalDevice *physical_device,
				   uint32_t *queue_family_index,
				   VkPhysicalDeviceProperties *selected_properties)
{
	VkPhysicalDevice *devices;
	uint32_t device_count = 0;
	uint32_t i;
	bool found = false;

	if (check_vk(vkEnumeratePhysicalDevices(instance, &device_count, NULL),
		     "vkEnumeratePhysicalDevices(count)"))
		return false;
	if (!device_count) {
		fprintf(stderr, "Vulkan reported no physical devices\n");
		return false;
	}

	devices = calloc(device_count, sizeof(*devices));
	if (!devices) {
		fprintf(stderr, "out of memory enumerating Vulkan devices\n");
		return false;
	}
	if (check_vk(vkEnumeratePhysicalDevices(instance, &device_count, devices),
		     "vkEnumeratePhysicalDevices(list)")) {
		free(devices);
		return false;
	}

	for (i = 0; i < device_count; i++) {
		VkPhysicalDeviceProperties properties;
		uint32_t family_index;
		bool target;

		vkGetPhysicalDeviceProperties(devices[i], &properties);
		target = is_target_device(&properties);
		printf("available Vulkan device: %s (vendor 0x%04x, device 0x%04x)\n",
		       properties.deviceName, properties.vendorID, properties.deviceID);

		if (!host_selftest && !target)
			continue;
		if (!has_graphics_queue(devices[i], &family_index))
			continue;

		*physical_device = devices[i];
		*queue_family_index = family_index;
		*selected_properties = properties;
		found = true;
		break;
	}

	free(devices);
	if (!found) {
		if (host_selftest)
			fprintf(stderr, "no Vulkan device with a graphics queue was found\n");
		else
			fprintf(stderr,
				"Quest mode requires a Qualcomm Adreno 540; use --host-selftest only for a host test\n");
	}
	return found;
}

static int find_memory_type(VkPhysicalDevice physical_device,
			    uint32_t memory_type_bits,
			    VkMemoryPropertyFlags required,
			    VkMemoryPropertyFlags preferred,
			    uint32_t *memory_type_index,
			    VkMemoryPropertyFlags *selected_flags)
{
	VkPhysicalDeviceMemoryProperties memory_properties;
	uint32_t i;
	int fallback = -1;

	vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
	for (i = 0; i < memory_properties.memoryTypeCount; i++) {
		VkMemoryPropertyFlags flags;

		if (!(memory_type_bits & (1u << i)))
			continue;
		flags = memory_properties.memoryTypes[i].propertyFlags;
		if ((flags & required) != required)
			continue;
		if ((flags & preferred) == preferred) {
			*memory_type_index = i;
			*selected_flags = flags;
			return 0;
		}
		if (fallback < 0)
			fallback = (int)i;
	}

	if (fallback < 0)
		return -1;
	*memory_type_index = (uint32_t)fallback;
	*selected_flags = memory_properties.memoryTypes[fallback].propertyFlags;
	return 0;
}

static int create_buffer(VkPhysicalDevice physical_device, VkDevice device,
			 VkDeviceSize size, VkBufferUsageFlags usage,
			 VkMemoryPropertyFlags required,
			 VkMemoryPropertyFlags preferred,
			 struct buffer_resource *resource)
{
	VkBufferCreateInfo buffer_info = {
		.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
		.size = size,
		.usage = usage,
		.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
	};
	VkMemoryRequirements requirements;
	VkMemoryAllocateInfo allocation_info = {
		.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
	};
	VkMemoryPropertyFlags memory_flags;
	uint32_t memory_type_index;

	if (check_vk(vkCreateBuffer(device, &buffer_info, NULL, &resource->buffer),
		     "vkCreateBuffer"))
		return -1;
	vkGetBufferMemoryRequirements(device, resource->buffer, &requirements);
	if (find_memory_type(physical_device, requirements.memoryTypeBits, required,
			     preferred, &memory_type_index, &memory_flags)) {
		fprintf(stderr, "no compatible memory type for readback buffer\n");
		return -1;
	}

	allocation_info.allocationSize = requirements.size;
	allocation_info.memoryTypeIndex = memory_type_index;
	if (check_vk(vkAllocateMemory(device, &allocation_info, NULL,
				      &resource->memory),
		     "vkAllocateMemory(buffer)"))
		return -1;
	if (check_vk(vkBindBufferMemory(device, resource->buffer, resource->memory, 0),
		     "vkBindBufferMemory"))
		return -1;
	resource->coherent =
		(memory_flags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
	return 0;
}

static void expected_pixel(uint32_t x, uint32_t y, uint8_t rgba[4])
{
	uint32_t column = x / 11u;
	uint32_t row = y / 9u;
	uint32_t index = (column * 3u + row * 5u + column * row) % 6u;

	memcpy(rgba, palette[index], 4);
}

static int check_pixels(const uint8_t *pixels, uint32_t clipped)
{
	uint32_t x, y;
	uint32_t mismatches = 0;
	uint32_t shown = 0;

	for (y = 0; y < IMAGE_HEIGHT; y++) {
		for (x = 0; x < IMAGE_WIDTH; x++) {
			uint8_t expected[4];
			const uint8_t *actual = pixels +
				((size_t)y * IMAGE_WIDTH + x) * 4u;

			expected_pixel(x, y, expected);
			if (x < clipped)
				memset(expected, 0, 3);
			if (memcmp(actual, expected, sizeof(expected)) == 0)
				continue;

			mismatches++;
			if (shown < 16) {
				fprintf(stderr,
					"pixel (%u,%u): expected %u,%u,%u,%u; got %u,%u,%u,%u\n",
					x, y, expected[0], expected[1], expected[2],
					expected[3], actual[0], actual[1], actual[2],
					actual[3]);
				shown++;
			}
		}
	}

	if (mismatches) {
		fprintf(stderr, "%u of %u pixels did not match\n", mismatches,
			IMAGE_WIDTH * IMAGE_HEIGHT);
		return -1;
	}

	return 0;
}

/* Only publish checked pixels and refuse to overwrite a previous run. */
static int save_pixels(const char *path, const void *pixels)
{
	const size_t size = IMAGE_WIDTH * IMAGE_HEIGHT * 4;
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
	ssize_t written;

	if (fd < 0) {
		perror(path);
		return -1;
	}
	written = write(fd, pixels, size);
	if (close(fd) || written != (ssize_t)size) {
		fprintf(stderr, "could not save complete frame to %s\n", path);
		unlink(path);
		return -1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties physical_properties;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory image_memory = VK_NULL_HANDLE;
	VkImageView image_view = VK_NULL_HANDLE;
	VkRenderPass render_pass = VK_NULL_HANDLE;
	VkFramebuffer framebuffer = VK_NULL_HANDLE;
	VkShaderModule vertex_shader = VK_NULL_HANDLE;
	VkShaderModule fragment_shader = VK_NULL_HANDLE;
	VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
	VkPipeline pipeline = VK_NULL_HANDLE;
	VkCommandPool command_pool = VK_NULL_HANDLE;
	VkCommandBuffer command_buffer = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	struct buffer_resource readback = { 0 };
	uint32_t queue_family_index = 0;
	uint32_t *vertex_words = NULL;
	uint32_t *fragment_words = NULL;
	size_t vertex_word_count = 0;
	size_t fragment_word_count = 0;
	const char *vertex_path = NULL;
	const char *fragment_path = NULL;
	const char *output_path = NULL;
	bool host_selftest = false;
	uint32_t frames = 1;
	bool unsafe_to_destroy = false;
	void *mapped = NULL;
	int status = EXIT_FAILURE;
	int i;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--host-selftest") == 0) {
			host_selftest = true;
		} else if (!strcmp(argv[i], "--repeat")) {
			frames = 24;
		} else if (!strcmp(argv[i], "--save-rgba") && !output_path && i + 1 < argc) {
			output_path = argv[++i];
		} else if (argv[i][0] == '-') {
			fprintf(stderr, "invalid option or missing argument: %s\n", argv[i]);
			return EXIT_FAILURE;
		} else if (!vertex_path) {
			vertex_path = argv[i];
		} else if (!fragment_path) {
			fragment_path = argv[i];
		} else {
			fprintf(stderr, "unexpected argument: %s\n", argv[i]);
			return EXIT_FAILURE;
		}
	}
	if (!vertex_path || !fragment_path) {
		fprintf(stderr,
			"usage: %s [--host-selftest] [--repeat] [--save-rgba file] vertex.spv fragment.spv\n",
			argv[0]);
		return EXIT_FAILURE;
	}

	if (load_spirv(vertex_path, &vertex_words, &vertex_word_count) ||
	    load_spirv(fragment_path, &fragment_words, &fragment_word_count))
		goto out;

	{
		VkApplicationInfo application_info = {
			.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
			.pApplicationName = "monterey-vulkan-draw-test",
			.applicationVersion = VK_MAKE_VERSION(1, 0, 0),
			.pEngineName = "none",
			.engineVersion = VK_MAKE_VERSION(1, 0, 0),
			.apiVersion = VK_API_VERSION_1_0,
		};
		VkInstanceCreateInfo instance_info = {
			.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
			.pApplicationInfo = &application_info,
		};

		if (check_vk(vkCreateInstance(&instance_info, NULL, &instance),
			     "vkCreateInstance"))
			goto out;
	}

	if (!select_physical_device(instance, host_selftest, &physical_device,
				     &queue_family_index, &physical_properties))
		goto out;
	printf("selected Vulkan device: %s (vendor 0x%04x, device 0x%04x, API %u.%u.%u)%s\n",
	       physical_properties.deviceName, physical_properties.vendorID,
	       physical_properties.deviceID,
	       VK_VERSION_MAJOR(physical_properties.apiVersion),
	       VK_VERSION_MINOR(physical_properties.apiVersion),
	       VK_VERSION_PATCH(physical_properties.apiVersion),
	       host_selftest ? " [host selftest]" : "");

	{
		float queue_priority = 1.0f;
		VkDeviceQueueCreateInfo queue_info = {
			.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
			.queueFamilyIndex = queue_family_index,
			.queueCount = 1,
			.pQueuePriorities = &queue_priority,
		};
		VkDeviceCreateInfo device_info = {
			.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
			.queueCreateInfoCount = 1,
			.pQueueCreateInfos = &queue_info,
		};

		if (check_vk(vkCreateDevice(physical_device, &device_info, NULL,
					    &device),
			     "vkCreateDevice"))
			goto out;
		vkGetDeviceQueue(device, queue_family_index, 0, &queue);
	}

	{
		VkFormatProperties format_properties;
		VkImageCreateInfo image_info = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
			.imageType = VK_IMAGE_TYPE_2D,
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.extent = { IMAGE_WIDTH, IMAGE_HEIGHT, 1 },
			.mipLevels = 1,
			.arrayLayers = 1,
			.samples = VK_SAMPLE_COUNT_1_BIT,
			.tiling = VK_IMAGE_TILING_OPTIMAL,
			.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
				 VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
			.sharingMode = VK_SHARING_MODE_EXCLUSIVE,
			.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
		};
		VkMemoryRequirements requirements;
		VkMemoryAllocateInfo allocation_info = {
			.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
		};
		VkMemoryPropertyFlags memory_flags;
		uint32_t memory_type_index;

		vkGetPhysicalDeviceFormatProperties(physical_device,
						   VK_FORMAT_R8G8B8A8_UNORM,
						   &format_properties);
		if (!(format_properties.optimalTilingFeatures &
		      VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) {
			fprintf(stderr,
				"VK_FORMAT_R8G8B8A8_UNORM cannot be a color attachment\n");
			goto out;
		}
		if (check_vk(vkCreateImage(device, &image_info, NULL, &image),
			     "vkCreateImage"))
			goto out;
		vkGetImageMemoryRequirements(device, image, &requirements);
		if (find_memory_type(physical_device, requirements.memoryTypeBits, 0,
				     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
				     &memory_type_index, &memory_flags)) {
			fprintf(stderr, "no compatible memory type for color image\n");
			goto out;
		}
		allocation_info.allocationSize = requirements.size;
		allocation_info.memoryTypeIndex = memory_type_index;
		if (check_vk(vkAllocateMemory(device, &allocation_info, NULL,
					      &image_memory),
			     "vkAllocateMemory(image)"))
			goto out;
		if (check_vk(vkBindImageMemory(device, image, image_memory, 0),
			     "vkBindImageMemory"))
			goto out;
	}

	{
		VkImageViewCreateInfo view_info = {
			.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
			.image = image,
			.viewType = VK_IMAGE_VIEW_TYPE_2D,
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.components = {
				.r = VK_COMPONENT_SWIZZLE_IDENTITY,
				.g = VK_COMPONENT_SWIZZLE_IDENTITY,
				.b = VK_COMPONENT_SWIZZLE_IDENTITY,
				.a = VK_COMPONENT_SWIZZLE_IDENTITY,
			},
			.subresourceRange = {
				.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
				.baseMipLevel = 0,
				.levelCount = 1,
				.baseArrayLayer = 0,
				.layerCount = 1,
			},
		};

		if (check_vk(vkCreateImageView(device, &view_info, NULL, &image_view),
			     "vkCreateImageView"))
			goto out;
	}

	{
		VkAttachmentDescription attachment = {
			.format = VK_FORMAT_R8G8B8A8_UNORM,
			.samples = VK_SAMPLE_COUNT_1_BIT,
			.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
			.storeOp = VK_ATTACHMENT_STORE_OP_STORE,
			.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
			.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
			.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
			.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		};
		VkAttachmentReference color_reference = {
			.attachment = 0,
			.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		};
		VkSubpassDescription subpass = {
			.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
			.colorAttachmentCount = 1,
			.pColorAttachments = &color_reference,
		};
		VkSubpassDependency dependencies[2] = {
			{
				.srcSubpass = VK_SUBPASS_EXTERNAL,
				.dstSubpass = 0,
				.srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				.srcAccessMask = 0,
				.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			},
			{
				.srcSubpass = 0,
				.dstSubpass = VK_SUBPASS_EXTERNAL,
				.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
				.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
				.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
			},
		};
		VkRenderPassCreateInfo render_pass_info = {
			.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
			.attachmentCount = 1,
			.pAttachments = &attachment,
			.subpassCount = 1,
			.pSubpasses = &subpass,
			.dependencyCount = 2,
			.pDependencies = dependencies,
		};

		if (check_vk(vkCreateRenderPass(device, &render_pass_info, NULL,
						&render_pass),
			     "vkCreateRenderPass"))
			goto out;
	}

	{
		VkFramebufferCreateInfo framebuffer_info = {
			.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
			.renderPass = render_pass,
			.attachmentCount = 1,
			.pAttachments = &image_view,
			.width = IMAGE_WIDTH,
			.height = IMAGE_HEIGHT,
			.layers = 1,
		};

		if (check_vk(vkCreateFramebuffer(device, &framebuffer_info, NULL,
						 &framebuffer),
			     "vkCreateFramebuffer"))
			goto out;
	}

	{
		VkShaderModuleCreateInfo vertex_info = {
			.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = vertex_word_count * sizeof(uint32_t),
			.pCode = vertex_words,
		};
		VkShaderModuleCreateInfo fragment_info = {
			.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
			.codeSize = fragment_word_count * sizeof(uint32_t),
			.pCode = fragment_words,
		};

		if (check_vk(vkCreateShaderModule(device, &vertex_info, NULL,
						  &vertex_shader),
			     "vkCreateShaderModule(vertex)"))
			goto out;
		if (check_vk(vkCreateShaderModule(device, &fragment_info, NULL,
						  &fragment_shader),
			     "vkCreateShaderModule(fragment)"))
			goto out;
	}

	{
		VkPipelineShaderStageCreateInfo stages[2] = {
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_VERTEX_BIT,
				.module = vertex_shader,
				.pName = "main",
			},
			{
				.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
				.stage = VK_SHADER_STAGE_FRAGMENT_BIT,
				.module = fragment_shader,
				.pName = "main",
			},
		};
		VkPipelineVertexInputStateCreateInfo vertex_input = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
		};
		VkPipelineInputAssemblyStateCreateInfo input_assembly = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
			.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
		};
		VkViewport viewport = {
			.x = 0.0f,
			.y = 0.0f,
			.width = (float)IMAGE_WIDTH,
			.height = (float)IMAGE_HEIGHT,
			.minDepth = 0.0f,
			.maxDepth = 1.0f,
		};
		VkRect2D scissor = {
			.offset = { 0, 0 },
			.extent = { IMAGE_WIDTH, IMAGE_HEIGHT },
		};
		VkPipelineViewportStateCreateInfo viewport_state = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
			.viewportCount = 1,
			.pViewports = &viewport,
			.scissorCount = 1,
			.pScissors = &scissor,
		};
		VkPipelineRasterizationStateCreateInfo rasterization = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
			.polygonMode = VK_POLYGON_MODE_FILL,
			.cullMode = VK_CULL_MODE_NONE,
			.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
			.lineWidth = 1.0f,
		};
		VkPipelineMultisampleStateCreateInfo multisample = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
			.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
		};
		VkPipelineColorBlendAttachmentState blend_attachment = {
			.blendEnable = VK_FALSE,
			.colorWriteMask = VK_COLOR_COMPONENT_R_BIT |
					  VK_COLOR_COMPONENT_G_BIT |
					  VK_COLOR_COMPONENT_B_BIT |
					  VK_COLOR_COMPONENT_A_BIT,
		};
		VkPipelineColorBlendStateCreateInfo color_blend = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
			.attachmentCount = 1,
			.pAttachments = &blend_attachment,
		};
		VkPipelineLayoutCreateInfo layout_info = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
		};
		VkDynamicState scissor_state = VK_DYNAMIC_STATE_SCISSOR;
		VkPipelineDynamicStateCreateInfo dynamic = {
			.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
			.dynamicStateCount = 1,
			.pDynamicStates = &scissor_state,
		};
		VkGraphicsPipelineCreateInfo pipeline_info = {
			.pDynamicState = frames > 1 ? &dynamic : NULL,
			.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
			.stageCount = 2,
			.pStages = stages,
			.pVertexInputState = &vertex_input,
			.pInputAssemblyState = &input_assembly,
			.pViewportState = &viewport_state,
			.pRasterizationState = &rasterization,
			.pMultisampleState = &multisample,
			.pColorBlendState = &color_blend,
			.layout = VK_NULL_HANDLE,
			.renderPass = render_pass,
			.subpass = 0,
		};

		if (check_vk(vkCreatePipelineLayout(device, &layout_info, NULL,
						    &pipeline_layout),
			     "vkCreatePipelineLayout"))
			goto out;
		pipeline_info.layout = pipeline_layout;
		if (check_vk(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
						       &pipeline_info, NULL, &pipeline),
			     "vkCreateGraphicsPipelines"))
			goto out;
	}

	if (create_buffer(physical_device, device,
			  (VkDeviceSize)IMAGE_WIDTH * IMAGE_HEIGHT * 4u,
			  VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
			  VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &readback))
		goto out;

	{
		VkCommandPoolCreateInfo pool_info = {
			.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
			.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
			.queueFamilyIndex = queue_family_index,
		};
		VkCommandBufferAllocateInfo command_info = {
			.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
			.commandPool = VK_NULL_HANDLE,
			.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
			.commandBufferCount = 1,
		};

		if (check_vk(vkCreateCommandPool(device, &pool_info, NULL, &command_pool),
			     "vkCreateCommandPool"))
			goto out;
		command_info.commandPool = command_pool;
		if (check_vk(vkAllocateCommandBuffers(device, &command_info,
						      &command_buffer),
			     "vkAllocateCommandBuffers"))
			goto out;
	}

	/* A stale readback must fail even when command and image storage are reused. */
	for (uint32_t frame = 0; frame < frames; frame++) {
		uint32_t clipped = frame * 7 % IMAGE_WIDTH;
		VkRect2D clip = {
			.offset = { clipped, 0 },
			.extent = { IMAGE_WIDTH - clipped, IMAGE_HEIGHT },
		};

		if (frame && check_vk(vkResetCommandPool(device, command_pool, 0),
				      "vkResetCommandPool"))
			goto out;

		{
			VkCommandBufferBeginInfo begin_info = {
				.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
				.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
			};
			VkClearValue clear_value = {
				.color = { .float32 = { 0.0f, 0.0f, 0.0f, 1.0f } },
			};
			VkRenderPassBeginInfo render_begin = {
				.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
				.renderPass = render_pass,
				.framebuffer = framebuffer,
				.renderArea = {
					.offset = { 0, 0 },
					.extent = { IMAGE_WIDTH, IMAGE_HEIGHT },
				},
				.clearValueCount = 1,
				.pClearValues = &clear_value,
			};
			VkMemoryBarrier image_barrier = {
				.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
				.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
				.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
			};
			VkBufferImageCopy copy = {
				.bufferOffset = 0,
				.bufferRowLength = 0,
				.bufferImageHeight = 0,
				.imageSubresource = {
					.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
					.mipLevel = 0,
					.baseArrayLayer = 0,
					.layerCount = 1,
				},
				.imageOffset = { 0, 0, 0 },
				.imageExtent = { IMAGE_WIDTH, IMAGE_HEIGHT, 1 },
			};
			VkBufferMemoryBarrier host_barrier = {
				.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
				.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
				.dstAccessMask = VK_ACCESS_HOST_READ_BIT,
				.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
				.buffer = readback.buffer,
				.offset = 0,
				.size = VK_WHOLE_SIZE,
			};

			if (check_vk(vkBeginCommandBuffer(command_buffer, &begin_info),
				     "vkBeginCommandBuffer"))
				goto out;
			vkCmdBeginRenderPass(command_buffer, &render_begin,
					     VK_SUBPASS_CONTENTS_INLINE);
			vkCmdBindPipeline(command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
					  pipeline);
			if (frames > 1)
				vkCmdSetScissor(command_buffer, 0, 1, &clip);
			vkCmdDraw(command_buffer, 3, 1, 0, 0);
			vkCmdEndRenderPass(command_buffer);
			vkCmdPipelineBarrier(command_buffer,
					     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
					     VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &image_barrier,
					     0, NULL, 0, NULL);
			vkCmdCopyImageToBuffer(command_buffer, image,
					       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
					       readback.buffer, 1, &copy);
			vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_TRANSFER_BIT,
					     VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1,
					     &host_barrier, 0, NULL);
			if (check_vk(vkEndCommandBuffer(command_buffer),
				     "vkEndCommandBuffer"))
				goto out;
		}

		{
			VkFenceCreateInfo fence_info = {
				.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
			};
			VkSubmitInfo submit_info = {
				.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
				.commandBufferCount = 1,
				.pCommandBuffers = &command_buffer,
			};
			VkResult wait_result;

			if (check_vk(vkCreateFence(device, &fence_info, NULL, &fence),
				     "vkCreateFence"))
				goto out;
			if (check_vk(vkQueueSubmit(queue, 1, &submit_info, fence),
				     "vkQueueSubmit"))
				goto out;

			wait_result = vkWaitForFences(device, 1, &fence, VK_TRUE,
						      FENCE_TIMEOUT_NS);
			if (wait_result != VK_SUCCESS) {
				check_vk(wait_result, "vkWaitForFences");
				/* Do not free resources which may still be in use by the queue. */
				unsafe_to_destroy = true;
				goto out;
			}
		}

		if (check_vk(vkMapMemory(device, readback.memory, 0, VK_WHOLE_SIZE, 0,
					 &mapped),
			     "vkMapMemory(readback)"))
			goto out;
		if (!readback.coherent) {
			VkMappedMemoryRange range = {
				.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
				.memory = readback.memory,
				.offset = 0,
				.size = VK_WHOLE_SIZE,
			};

			if (check_vk(vkInvalidateMappedMemoryRanges(device, 1, &range),
				     "vkInvalidateMappedMemoryRanges"))
				goto out;
		}
		if (check_pixels(mapped, clipped))
			goto out;
		if (frame + 1 == frames && output_path && save_pixels(output_path, mapped))
			goto out;

		vkUnmapMemory(device, readback.memory);
		mapped = NULL;
		vkDestroyFence(device, fence, NULL);
		fence = VK_NULL_HANDLE;
	}
	if (frames > 1)
		printf("Verified %u changing frames on one device\n", frames);
	printf("PASS: all %u pixels match the rendered %ux%u pattern\n",
	       IMAGE_WIDTH * IMAGE_HEIGHT, IMAGE_WIDTH, IMAGE_HEIGHT);
	status = EXIT_SUCCESS;

out:
	if (!unsafe_to_destroy) {
		if (mapped && device && readback.memory)
			vkUnmapMemory(device, readback.memory);
		if (device && fence)
			vkDestroyFence(device, fence, NULL);
		if (device && command_pool)
			vkDestroyCommandPool(device, command_pool, NULL);
		if (device && framebuffer)
			vkDestroyFramebuffer(device, framebuffer, NULL);
		if (device && pipeline)
			vkDestroyPipeline(device, pipeline, NULL);
		if (device && pipeline_layout)
			vkDestroyPipelineLayout(device, pipeline_layout, NULL);
		if (device && vertex_shader)
			vkDestroyShaderModule(device, vertex_shader, NULL);
		if (device && fragment_shader)
			vkDestroyShaderModule(device, fragment_shader, NULL);
		if (device && render_pass)
			vkDestroyRenderPass(device, render_pass, NULL);
		if (device && image_view)
			vkDestroyImageView(device, image_view, NULL);
		if (device && image)
			vkDestroyImage(device, image, NULL);
		if (device && image_memory)
			vkFreeMemory(device, image_memory, NULL);
		if (device && readback.buffer)
			vkDestroyBuffer(device, readback.buffer, NULL);
		if (device && readback.memory)
			vkFreeMemory(device, readback.memory, NULL);
		if (device)
			vkDestroyDevice(device, NULL);
		if (instance)
			vkDestroyInstance(instance, NULL);
	}
	free(vertex_words);
	free(fragment_words);
	return status;
}
