// Part of ps2-native-recomp, GPL-3.0-or-later. See present_capture.hpp. PCSX2 calls Vulkan through pointers of its own (VKEntryPoints.h):
// vkQueuePresentKHR's is replaced, and vkCreateSwapchainKHR's, because an image that may be copied has to be asked for.
#include "present_capture.hpp"

#include "GS/Renderers/Vulkan/GSDeviceVK.h"
#include "GS/Renderers/Vulkan/VKLoader.h"

#include <cstring>

namespace capture {

#ifndef _WIN32
std::function<void(const Fetch&)> on_present; // Windows: present_capture.cpp
#endif

namespace {

PFN_vkCreateSwapchainKHR g_create = nullptr;
PFN_vkQueuePresentKHR g_present = nullptr;
VkExtent2D g_size{};
VkFormat g_format{};

VKAPI_ATTR VkResult VKAPI_CALL create(VkDevice device, const VkSwapchainCreateInfoKHR* info, const VkAllocationCallbacks* more, VkSwapchainKHR* chain)
{
	VkSwapchainCreateInfoKHR with = *info;
	with.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	const VkResult result = g_create(device, &with, more, chain);
	if (result == VK_SUCCESS)
	{
		g_size = info->imageExtent;
		g_format = info->imageFormat;
	}
	return result;
}

bool fetch(VkQueue queue, const VkPresentInfoKHR& info, Picture& to)
{
	const VkDevice device = GSDeviceVK::GetInstance()->GetDevice();
	if (!g_size.width || (g_format != VK_FORMAT_R8G8B8A8_UNORM && g_format != VK_FORMAT_B8G8R8A8_UNORM))
		return false;
	vkQueueWaitIdle(queue);
	VkImage images[16];
	u32 count = 16;
	if (vkGetSwapchainImagesKHR(device, info.pSwapchains[0], &count, images) != VK_SUCCESS)
		return false;

	VkPhysicalDeviceMemoryProperties memory;
	vkGetPhysicalDeviceMemoryProperties(GSDeviceVK::GetInstance()->GetPhysicalDevice(), &memory);
	VkBufferCreateInfo flat{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	flat.size = static_cast<VkDeviceSize>(g_size.width) * g_size.height * 4;
	flat.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VkBuffer buffer = VK_NULL_HANDLE;
	vkCreateBuffer(device, &flat, nullptr, &buffer);
	VkMemoryRequirements needs;
	vkGetBufferMemoryRequirements(device, buffer, &needs);
	VkMemoryAllocateInfo room{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, needs.size, 0};
	constexpr VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
	while (room.memoryTypeIndex < memory.memoryTypeCount &&
		   (!(needs.memoryTypeBits >> room.memoryTypeIndex & 1) || (memory.memoryTypes[room.memoryTypeIndex].propertyFlags & wanted) != wanted))
		room.memoryTypeIndex++;
	VkDeviceMemory bytes = VK_NULL_HANDLE;
	VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, GSDeviceVK::GetInstance()->GetGraphicsQueueFamilyIndex()};
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer list = VK_NULL_HANDLE;
	bool ok = vkAllocateMemory(device, &room, nullptr, &bytes) == VK_SUCCESS && vkBindBufferMemory(device, buffer, bytes, 0) == VK_SUCCESS &&
	          vkCreateCommandPool(device, &pool_info, nullptr, &pool) == VK_SUCCESS;
	if (ok)
	{
		const VkCommandBufferAllocateInfo one{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
		vkAllocateCommandBuffers(device, &one, &list);
		const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
		vkBeginCommandBuffer(list, &begin);
		VkImageMemoryBarrier turn{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
			VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, images[info.pImageIndices[0]], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
		const auto barrier = [&] {
			vkCmdPipelineBarrier(list, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &turn);
		};
		barrier();
		const VkBufferImageCopy all{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {g_size.width, g_size.height, 1}};
		vkCmdCopyImageToBuffer(list, turn.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &all);
		std::swap(turn.oldLayout, turn.newLayout);
		barrier();
		vkEndCommandBuffer(list);
		VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
		submit.commandBufferCount = 1;
		submit.pCommandBuffers = &list;
		void* bits = nullptr;
		ok = vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS && vkQueueWaitIdle(queue) == VK_SUCCESS &&
		     vkMapMemory(device, bytes, 0, VK_WHOLE_SIZE, 0, &bits) == VK_SUCCESS;
		if (ok)
		{
			to.width = g_size.width;
			to.height = g_size.height;
			to.rgba.resize(static_cast<size_t>(to.width) * to.height);
			std::memcpy(to.rgba.data(), bits, to.rgba.size() * 4);
			for (std::uint32_t& c : to.rgba)
				c = 0xFF000000u | (g_format == VK_FORMAT_B8G8R8A8_UNORM ? (c & 0xFF00u) | (c >> 16 & 0xFFu) | (c & 0xFFu) << 16 : c & 0xFFFFFFu);
			vkUnmapMemory(device, bytes);
		}
	}
	vkDestroyCommandPool(device, pool, nullptr);
	vkDestroyBuffer(device, buffer, nullptr);
	vkFreeMemory(device, bytes, nullptr);
	return ok;
}

VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue queue, const VkPresentInfoKHR* info)
{
	if (on_present)
		on_present([&](Picture& to) { return fetch(queue, *info, to); });
	return g_present(queue, info);
}

} // namespace

bool install_vulkan()
{
	if (!vkCreateSwapchainKHR || !vkQueuePresentKHR)
		return false;
	g_create = std::exchange(vkCreateSwapchainKHR, create);
	g_present = std::exchange(vkQueuePresentKHR, present);
	return true;
}

} // namespace capture
