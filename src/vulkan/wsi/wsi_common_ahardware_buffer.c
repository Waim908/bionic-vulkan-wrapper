#include "wsi_common.h"
#include "wsi_common_private.h"
#include "vk_log.h"
#include "drm-uapi/drm_fourcc.h"
#include <android/hardware_buffer.h>
#include <stdlib.h>

#define AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM 5

/*
 * The modifier a swapchain image reports to a consumer that receives the
 * AHardwareBuffer rather than a dma-buf.
 *
 * Only a linear allocation can be described by a pitch and a size, which is
 * all the receiving side is told; a compressed allocation's stride field
 * describes a macro-tile and means nothing as a row pitch. Samples are
 * therefore allocated linear-only, and the modifier says so instead of
 * carrying a private marker that a consumer would have to know about.
 */
#define WSI_AHB_MODIFIER DRM_FORMAT_MOD_LINEAR
enum wsi_swapchain_blit_type
wsi_get_ahardware_buffer_blit_type(const struct wsi_device *wsi,
                      const struct wsi_base_image_params *params,
                                   VkDevice device)
{
   AHardwareBuffer *ahardware_buffer;
   VkResult result;
   if (wsi->needs_blit)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   /* 排障开关：设了就走 blit 那条路（渲染到私有的 optimal image，present
    * 时每帧拷进 AHB）。用来把"画面异常"归因到 AHB 直渲还是合成器那一侧，
    * 不用为了对比重新编一份 wrapper。 */
   if (getenv("WSI_AHB_BLIT") != NULL)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   /* 探测必须用下面 wsi_configure_ahardware_buffer_image() 真正会申请的
    * 格式和 usage，否则它回答的不是"这张 swapchain 能不能直接给 AHB 渲染"。
    *
    * 原来这里固定用 B8G8R8A8。这台 Unisoc/Mali 的 gralloc 在 BGRA 上叠
    * CPU_READ_OFTEN|CPU_WRITE_OFTEN 直接分配失败，于是探测一路走到 return
    * WSI_SWAPCHAIN_IMAGE_BLIT，把整条 swapchain 判成"需要 blit"：每帧
    * present 都要跑一次全屏 CmdCopyImage 加两条 pipeline barrier，纯属白做。
    * 而实际申请走的是 to_ahardware_buffer_format()，8888 系里只有调用方
    * 明确要 BGRA 才给 BGRA，其余都是 RGBA，RGBA 加同一套 usage 是能分配的。
    *
    * CPU 那两个 flag 不能在这里去掉：usage 少了它们，gralloc 会给压缩或
    * tiled 布局，合成器按线性只接 linear 分配，导入会直接失败。所以探测
    * 与真实分配保持逐位一致。 */
   if (AHardwareBuffer_allocate(&(AHardwareBuffer_Desc){
      .width = 500,
      .height = 500,
      .layers = 1,
      .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
      .usage = AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
               AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN },
                                &ahardware_buffer) != 0)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      device, ahardware_buffer, &ahardware_buffer_props);
   AHardwareBuffer_release(ahardware_buffer);
   if (result != VK_SUCCESS)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   VkPhysicalDeviceExternalImageFormatInfo external_format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .pNext = NULL,
      .handleType =
         VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID,
   };
   VkPhysicalDeviceImageFormatInfo2 format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &external_format_info,
      .format = ahardware_buffer_format_props.format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_SAMPLED_BIT,
      .flags = 0u,
   };
   VkExternalImageFormatProperties external_format_props = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES,
      .pNext = NULL,
   };
   VkImageFormatProperties2 format_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &external_format_props,
   };
   result = wsi->GetPhysicalDeviceImageFormatProperties2(
      wsi->pdevice, &format_info, &format_props);
   if (result != VK_SUCCESS)
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   if (!(external_format_props.externalMemoryProperties.externalMemoryFeatures
         & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT))
      return WSI_SWAPCHAIN_IMAGE_BLIT;
   return WSI_SWAPCHAIN_NO_BLIT;
}

static VkResult
wsi_create_ahardware_buffer_image_mem(const struct wsi_swapchain *chain,
                                      const struct wsi_image_info *info,
                                      struct wsi_image *image)
{
   WSI_LOGT("not blitting");
   const struct wsi_device *wsi = chain->wsi;
   VkImage old_image = image->image;
   VkResult result;
   if (AHardwareBuffer_allocate(info->ahardware_buffer_desc,
                                &image->ahardware_buffer) != 0)
      return vk_errorf(NULL, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "Failed to allocate ahardware_buffer");
   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      chain->device, image->ahardware_buffer, &ahardware_buffer_props);
   if (result != VK_SUCCESS) {
      /* The allocation above already holds a reference; dropping the image
       * without releasing it would leak one full surface per failed create. */
      AHardwareBuffer_release(image->ahardware_buffer);
      image->ahardware_buffer = NULL;
      return result;
   }
   VkImageCreateInfo new_image_create_info = info->create;
   if (ahardware_buffer_format_props.externalFormat)
      new_image_create_info.flags &=
         ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   new_image_create_info.format = ahardware_buffer_format_props.format;
   result = wsi->CreateImage(chain->device,
                             &new_image_create_info,
                             &chain->alloc, &image->image);
   if (result != VK_SUCCESS)
      return vk_errorf(NULL, result, "Failed to create image");
   wsi->DestroyImage(chain->device, old_image, &chain->alloc);
   VkMemoryRequirements imageMemoryRequirements;
   wsi->GetImageMemoryRequirements(chain->device, image->image, &imageMemoryRequirements);

   const VkMemoryDedicatedAllocateInfo memory_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahardware_buffer_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &memory_dedicated_info,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo memory_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahardware_buffer_info,
      .allocationSize = ahardware_buffer_props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(
         wsi, ahardware_buffer_props.memoryTypeBits),
   };
   result = wsi->AllocateMemory(chain->device, &memory_info,
                                &chain->alloc, &image->memory);
   WSI_LOGT("wsi->AllocateMemory: %d", result);
   if (result != VK_SUCCESS)
      return vk_errorf(NULL, result, "Failed to allocate memory");
   image->num_planes = 1;
   image->drm_modifier = WSI_AHB_MODIFIER;
   return VK_SUCCESS;
}

static VkResult
wsi_create_ahardware_buffer_blit_context(const struct wsi_swapchain *chain,
                                         const struct wsi_image_info *info,
                                         struct wsi_image *image)
{
   WSI_LOGT("blitting");
   assert(chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT);
   const struct wsi_device *wsi = chain->wsi;
   VkResult result;
   const VkExternalMemoryHandleTypeFlags handle_types =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
   if (AHardwareBuffer_allocate(info->ahardware_buffer_desc,
                                &image->ahardware_buffer) != 0)
      return vk_errorf(NULL, VK_ERROR_OUT_OF_HOST_MEMORY,
                       "Failed to allocate ahardware_buffer");
   VkAndroidHardwareBufferFormatPropertiesANDROID ahardware_buffer_format_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID,
      .pNext = NULL,
   };
   VkAndroidHardwareBufferPropertiesANDROID ahardware_buffer_props = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,
      .pNext = &ahardware_buffer_format_props,
   };
   result = wsi->GetAndroidHardwareBufferPropertiesANDROID(
      chain->device, image->ahardware_buffer, &ahardware_buffer_props);
   if (result != VK_SUCCESS) {
      AHardwareBuffer_release(image->ahardware_buffer);
      image->ahardware_buffer = NULL;
      return result;
   }
   const VkExternalFormatANDROID external_format = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID,
      .externalFormat = ahardware_buffer_format_props.externalFormat,
   };
   const VkExternalMemoryImageCreateInfo external_memory_info = {
      .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
      .pNext = &external_format,
      .handleTypes = handle_types,
   };
   VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .pNext = &external_memory_info,
      .flags = 0u,
      .extent = info->create.extent,
      .format = ahardware_buffer_format_props.format,
      .imageType = VK_IMAGE_TYPE_2D,
      .mipLevels = 1,
      .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_LINEAR,
      .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
      .queueFamilyIndexCount =
         info->create.queueFamilyIndexCount,
      .pQueueFamilyIndices =
         info->create.pQueueFamilyIndices,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
   };

   // VVL if external_format.externalFormat
   // Validation Error: [ VUID-VkImageCreateInfo-pNext-01974 ] | MessageID = 0xee97da05
   // vkCreateImage(): pCreateInfo->pNext<VkExternalFormatANDROID>.externalFormat (40) is non-zero, format is VK_FORMAT_R8G8B8A8_UNORM.
   // Validation Error: [ VUID-VkImageCreateInfo-pNext-02397 ] | MessageID = 0xcac730da
   // vkCreateImage(): pCreateInfo->pNext<VkExternalFormatANDROID>.externalFormat (40) is non-zero, but usage is VK_IMAGE_USAGE_TRANSFER_DST_BIT.
   // Validation Error: [ VUID-VkImageCreateInfo-pNext-02398 ] | MessageID = 0xc94b7919
   // vkCreateImage(): pCreateInfo->pNext<VkExternalFormatANDROID>.externalFormat (40) is non-zero, but layout is VK_IMAGE_TILING_LINEAR.
   if (external_format.externalFormat != 0) {
      image_info.format = VK_FORMAT_UNDEFINED;
      image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
      image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
   }

   result = wsi->CreateImage(chain->device, &image_info,
                             &chain->alloc, &image->blit.image);
   if (result != VK_SUCCESS)
      return vk_errorf(NULL, result, "Failed create blit image");
   VkMemoryDedicatedAllocateInfo blit_mem_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .pNext = NULL,
      .image = image->blit.image,
      .buffer = VK_NULL_HANDLE,
   };
   VkImportAndroidHardwareBufferInfoANDROID import_ahardware_buffer_info = {
      .sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,
      .pNext = &blit_mem_dedicated_info,
      .buffer = image->ahardware_buffer,
   };
   VkMemoryAllocateInfo blit_mem_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &import_ahardware_buffer_info,
      .allocationSize = ahardware_buffer_props.allocationSize,
      .memoryTypeIndex =
         wsi_select_device_memory_type(
         wsi, ahardware_buffer_props.memoryTypeBits),
   };
   result = wsi->AllocateMemory(chain->device, &blit_mem_info,
                                &chain->alloc, &image->blit.memory);
   if (result != VK_SUCCESS)
      return vk_errorf(NULL, result, "Failed to allocate blit memory");
   result = wsi->BindImageMemory(chain->device, image->blit.image,
                                 image->blit.memory, 0);
   if (result != VK_SUCCESS)
      return result;
   VkMemoryRequirements reqs;
   wsi->GetImageMemoryRequirements(chain->device, image->image, &reqs);
   const VkMemoryDedicatedAllocateInfo memory_dedicated_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
      .image = image->image,
   };
   const VkMemoryAllocateInfo memory_info = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .pNext = &memory_dedicated_info,
      .allocationSize = reqs.size,
      .memoryTypeIndex =
         wsi_select_device_memory_type(wsi, reqs.memoryTypeBits),
   };
   result = wsi->AllocateMemory(chain->device, &memory_info,
                                &chain->alloc, &image->memory);
   if (result != VK_SUCCESS)
      return result;
   image->num_planes = 1;
   image->drm_modifier = WSI_AHB_MODIFIER;
   return VK_SUCCESS;
}

inline static uint32_t
to_ahardware_buffer_format(VkFormat format) {
   switch (format) {
   case VK_FORMAT_B8G8R8A8_SRGB:
   case VK_FORMAT_B8G8R8A8_UNORM:
      return AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM;
   case VK_FORMAT_R8G8B8A8_SRGB:
   case VK_FORMAT_R8G8B8A8_UNORM:
      /* 不少 SoC（比如 Unisoc/Mali）的 gralloc 不提供 BGRA，申请 BGRA 会被
       * 归一化成 RGBA；DXVK 1.10 的 d3d9 对 X8R8G8B8 的首选也正是 RGBA。 */
      return AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
   case VK_FORMAT_R5G6B5_UNORM_PACK16:
      return AHARDWAREBUFFER_FORMAT_R5G6B5_UNORM;
   case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      return AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
   default:
      unreachable("unsupported format");
   }
}

VkResult
wsi_configure_ahardware_buffer_image(
   const struct wsi_swapchain *chain,
   const VkSwapchainCreateInfoKHR *pCreateInfo,
   const struct wsi_base_image_params *params,
   struct wsi_image_info *info)
{
   assert(params->image_type == WSI_IMAGE_TYPE_AHB);
   assert(chain->blit.type == WSI_SWAPCHAIN_NO_BLIT ||
          chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT);
   const bool blit = chain->blit.type == WSI_SWAPCHAIN_IMAGE_BLIT;
   VkResult result;
   VkExternalMemoryHandleTypeFlags handle_type =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
   result = wsi_configure_image(chain, pCreateInfo,
                                blit ? 0 : handle_type, info);
   if (result != VK_SUCCESS)
      return result;
   VkPhysicalDeviceExternalImageFormatInfo external_format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO,
      .pNext = NULL,
      .handleType = handle_type,
   };
   VkPhysicalDeviceImageFormatInfo2 format_info = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
      .pNext = &external_format_info,
      .format = blit ? VK_FORMAT_R8G8B8A8_UNORM
                     : info->create.format,
      .type = VK_IMAGE_TYPE_2D,
      .tiling = blit ? VK_IMAGE_TILING_LINEAR
                     : info->create.tiling,
      .usage = blit ? VK_IMAGE_USAGE_TRANSFER_DST_BIT
                     : info->create.usage,
      .flags = blit ? 0u : info->create.flags,
   };
   VkAndroidHardwareBufferUsageANDROID ahardware_buffer_usage = {
      .sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_USAGE_ANDROID,
      .pNext = NULL,
   };
   VkImageFormatProperties2 format_props = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
      .pNext = &ahardware_buffer_usage,
   };
   result = chain->wsi->GetPhysicalDeviceImageFormatProperties2(
      chain->wsi->pdevice, &format_info, &format_props);
   if (result != VK_SUCCESS)
      return result;
   info->ahardware_buffer_desc = vk_zalloc(&chain->alloc,
      sizeof(AHardwareBuffer_Desc), 8, VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (!info->ahardware_buffer_desc) {
      wsi_destroy_image_info(chain, info);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   *info->ahardware_buffer_desc = (AHardwareBuffer_Desc) {
      .width = pCreateInfo->imageExtent.width,
      .height = pCreateInfo->imageExtent.height,
      .layers = pCreateInfo->imageArrayLayers,
      .format = blit
         ? AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM
         : to_ahardware_buffer_format(info->create.format),
      .usage = ahardware_buffer_usage.androidHardwareBufferUsage |
               AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
               /*
                * 合成器是用 eglGetNativeClientBufferANDROID() 把这块 AHB 变成
                * EGLImage 再采样的，而 EGL_ANDROID_get_native_client_buffer 要求
                * 传入的 AHB 带 GPU_SAMPLED_IMAGE 位；缺这一位的分配，该函数直接
                * 返回 NULL，合成器那边只看到一帧全黑，没有任何错误输出。
                *
                * 客户端（DXVK）建 swapchain 时只请求 COLOR_ATTACHMENT，驱动按
                * VkImageUsage 推出来的 androidHardwareBufferUsage 里就没有这一位
                * （vk_android.c 的 vk_image_usage_to_ahb_usage），所以必须由这里
                * 补上。blit 那条路一直没出问题，是因为它的用法里没有任何一位能
                * 映射成 AHB usage，最后落到了 GPU_SAMPLED_IMAGE 的兜底分支。
                */
               AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
               /* CPU 读写这两位不能按 blit 与否条件加上，直渲时同样要带：
                * 少了它们 gralloc 会给压缩或 tiled 布局（合成器只接 linear），
                * 而 header 里 modifier 又照 DRM_FORMAT_MOD_LINEAR 报，于是
                * 合成器把 tiled 数据当线性读，画面全黑且两侧都不报错。
                * 0001 的说明里已经写死了这条约束（探测与真实分配共用同一套
                * usage），这里当初加条件反而把它破坏了：WSI_AHB_BLIT 一撤，
                * 直渲就复现「窗口有内容(content=1)但一片黑」。 */
               AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
               AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN,
   };
   if (info->ahardware_buffer_desc->usage & AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER)
      info->ahardware_buffer_desc->usage &= ~AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
   if (blit) {
      wsi_configure_image_blit_image(chain, info);
      info->create_mem = wsi_create_ahardware_buffer_blit_context;
   } else {
      info->create_mem = wsi_create_ahardware_buffer_image_mem;
   }
   return VK_SUCCESS;
}



