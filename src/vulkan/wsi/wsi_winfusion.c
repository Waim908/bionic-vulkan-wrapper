/*
 * Copyright © 2026 WinFusion
 * SPDX-License-Identifier: MIT
 *
 * wrapper 专用的 wayland WSI：走 winfusion 的私有协议，不碰 mesa 的
 * wsi_common_wayland.c。
 *
 * 为什么不用 mesa 的 wayland 平台：
 *   - leegao 这套 wrapper 是给 winlator 的 x11 环境写的，本身没有 wayland WSI；
 *   - mesa 的 wayland 平台依赖 wl_drm / zwp_linux_dmabuf，在 bionic 容器里
 *     既编不过也跑不通；
 *   - winfusion 的合成器（weston-winfusion）不提供这两个全局，只提供
 *     zwp_winfusion_buffer_v1。
 *
 * 本文件的链路：
 *   wine 传 VK_KHR_wayland_surface -> 这里建 surface（绑私有协议）
 *   -> swapchain 每张 image 是一个 AHardwareBuffer（导出成 dma-buf）
 *   -> 用 socketpair 把 AHB 的序列化 handle 中继给合成器，换回 wl_buffer
 *   -> 渲染完 attach/commit，合成器把同一个 AHB 当 EGLImage 采样。
 *
 * 平台仍然只编 android：这里只用 wl_display / wl_surface 的代理与
 * VkWaylandSurfaceCreateInfoKHR 的类型，不启用 meson 的 wayland 平台。
 */

/* include 顺序有讲究：mesa 的 wsi 头会带进 vulkan_core.h，必须先于
 * android 的那些头（<vndk/window.h> / <android/hardware_buffer.h>）。
 * 反过来放会把 VkBool32 / VkResult 解析成函数类型，vulkan_core.h 里
 * 一片 "field declared as a function"。 */
#include "wsi_common.h"
#include "wsi_common_private.h"
#include "winfusion-protocol/winfusion-buffer-v1-client-protocol.h"
/* 显式同步：把本帧的 GPU 完成信号作为 acquire fence 交给合成器，由它们在 GPU
 * 侧等待（weston 的 gl-renderer 用 EGL_ANDROID_native_fence_sync + eglWaitSync
 * 消费），客户端一个字节都不用阻塞。协议是 wayland-protocols 里的标准那份，
 * 合成器（backend-winfusion）已经无条件 setup 了它，所以这里是纯客户端改动。 */
#include "winfusion-protocol/linux-explicit-synchronization-unstable-v1-client-protocol.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

/* 走 wine 进程的 stderr，会落到 winfusion 的 wine_logs.txt 里。
 * 这几行是排障用的：能直接看出 wsi 的入口有没有被调用到、
 * 以及 mesa 那句 pSupported 还要与 queue_supports_blit 相与的前置条件。
 *
 * 名字不能叫 WSI_LOG：wsi_common.h 已经定义过同名宏（走 wlog 与 android
 * log），重定义在这里是编译失败。我们只要 stderr，单独起名。
 *
 * 输出分档，由 WF_WSI_LOG_LEVEL 控制：
 *
 *   none    一个字都不输出
 *   error   只输出失败路径（WF_WSI_ERR）
 *   info    再加一次性事件（WF_WSI_LOG）：init / surface / swapchain 的建立与销毁 —— 默认
 *   trace   再加逐帧轨迹（WF_WSI_TRACE）：acquire / present / 每张 image
 *
 * 这里的默认保持原有行为（一次性事件照打）。实际发出去的档位由 winfusion 在
 * 启动容器时注入：调试设置里的「WSI 日志等级」，默认 none，且只有选了 Vulkan
 * Wrapper 驱动才注入，所以真机上正常跑是安静的。理由与逐帧档默认关一样：stderr 在
 * winfusion 里指向 /sdcard 上的日志
 * 文件，Android 的 sdcard 是 FUSE，每行都要跨进程写进 fuse daemon，一次 swapchain
 * 重建就是十几行，拖窗口时反复重建能刷到每秒几十行，既压帧率又盖住真正的瓶颈。
 *
 * WF_WSI_TRACE=1 是原来的逐帧开关，保留，等价于 WF_WSI_LOG_LEVEL=trace。 */
enum {
   WF_LOG_NONE,
   WF_LOG_ERROR,
   WF_LOG_INFO,
   WF_LOG_TRACE,
};

/* wsi_winfusion_read_log_level() 在 wsi_wl_init_wsi 里读一次，读之前按默认档
 * 走：此时能走到的只有 create_surface，它输出的就是失败路径。 */
static int wf_log_level = WF_LOG_INFO;

static const char *const wf_log_level_names[] = { "none", "error", "info", "trace" };

#define WF_WSI_LOG_AT(level, ...) do { \
   if ((level) <= wf_log_level) { \
      fprintf(stderr, "winfusion-wsi: " __VA_ARGS__); \
      fputc('\n', stderr); \
      fflush(stderr); \
   } \
} while (0)

#define WF_WSI_ERR(...)    WF_WSI_LOG_AT(WF_LOG_ERROR, __VA_ARGS__)
#define WF_WSI_LOG(...)    WF_WSI_LOG_AT(WF_LOG_INFO, __VA_ARGS__)
#define WF_WSI_TRACE(...)  WF_WSI_LOG_AT(WF_LOG_TRACE, __VA_ARGS__)

/* FIFO 下等合成器还图的两档参数。合成器按 120Hz 还缓冲，一帧 8.3 毫秒，
 * 所以轮询间隔取 200 微秒、总超时取 200 毫秒：正常情况十几次轮询就能拿到，
 * 超时只发生在合成器卡住或断开时，那时退化成复用，不把客户端锁死。 */
#define WF_FIFO_POLL_US 200
#define WF_FIFO_WAIT_US 200000

/* swapchain 至少给这么多张图，理由见 image_count 赋值处。8 张在 632x446 下
 * 约 9 MB，在 1280x720 下约 29 MB，相对游戏本身的显存占用可以忽略。 */
#define WF_MIN_IMAGE_COUNT 8

/* present 等本帧 GPU 完成的上限（纳秒）。
 *
 * 这是死锁兜底，不是节拍参数：正常一帧远小于它，触发只说明 GPU 或驱动卡住了，
 * 那时宁可让画面继续出（可能抽搐），也不能把合成器永久停在这里。500ms 已经
 * 低于"肉眼判定卡死"的量级，同时容得下 2fps 这种极端帧。 */
#define WF_PRESENT_WAIT_NS 500000000ull

#include <android/hardware_buffer.h>
/* AHardwareBuffer_getNativeHandle() 只在 vndk 那份头里，NDK 的
 * <android/hardware_buffer.h> 没有它。这个头只是多 include 了
 * <cutils/native_handle.h>，不像 <vndk/window.h> 会带进一堆窗口类型，
 * 放在 mesa 的 wsi 头之后是安全的。 */
#include <vndk/hardware_buffer.h>
#include <wayland-client.h>
/* 不要单独 include <vulkan/vulkan_wayland.h>：它不自带 vulkan_core.h，
 * 一旦排在 wsi_common.h 之前就会报 VkFlags / VKAPI_PTR 都是 unknown type。
 * VK_USE_PLATFORM_WAYLAND_KHR 打开时 vulkan.h 已经把它包含进来了。 */

#include "drm-uapi/drm_fourcc.h"
#include "util/macros.h"
#include "util/os_file.h"
#include "vk_alloc.h"
#include "vk_log.h"

/* mesa 的 wsi_common_wayland.c 里这个入口没有头文件声明（那边同文件内定义，
 * 编译器不报 missing-prototype 是它的编译单元自己的事），这里得自己声明，
 * 否则 -Werror=missing-prototypes 直接失败。 */
VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateWaylandSurfaceKHR(VkInstance instance,
                            const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
                            const VkAllocationCallbacks *pAllocator,
                            VkSurfaceKHR *pSurface);

/* 与 mesa-bionic 的 winfusion-buffer-v1 保持一致的 socket 布局头。
 * 合成器会校验 width/height/format/stride/size/modifier 与 AHB 的实际值，
 * 任何一项对不上都是协议错误。
 *
 * 这里没有颜色空间字段，是 AHB 本身就没有：AHardwareBuffer_Desc 里除
 * width/height/layers/format/usage/stride 只剩 rfu0/rfu1 两个保留位。位宽与
 * 通道序由 format 表达，而 sRGB/线性、色域、传递函数在 Android 上走的是
 * dataspace（native_window_set_buffers_data_space 把它挂到 BufferQueue），
 * 不在 AHB 里。所以这条链路只有 UNORM 语义：两端按同一套 UNORM 解释同一块
 * 内存，谁也不做 sRGB 解码。
 *
 * 要在这条路上支持 sRGB（含 10 位的 sRGB），缺的不是某个格式枚举 —— Vulkan
 * 根本没有 10 位 sRGB 格式，Android 自己也是用 A2B10G10R10_UNORM 配 dataspace
 * 表达的 —— 而是协议要多一个 dataspace 字段，生产者与合成器两端一起改。
 * 在那之前不要指望用「挑一个带 _SRGB 后缀的 VkFormat」来表达它。 */
#define WINFUSION_AHB_SOCKET_MAGIC 0x57464148u /* 'WFAH' */
/* 合成器（weston-winfusion/libweston/winfusion-ahb.c:238）只接受 version 1。 */
#define WINFUSION_AHB_SOCKET_VERSION 1u

struct winfusion_ahb_socket_header {
   uint32_t magic;
   uint32_t version;
   uint32_t width;
   uint32_t height;
   uint32_t format;
   uint32_t stride;
   uint64_t size;
   uint64_t modifier;
};

struct wsi_winfusion_surface {
   VkIcdSurfaceWayland base;
   struct zwp_winfusion_buffer_v1 *winfusion_buffer;
   /* 独立事件队列：绑协议时用它做 roundtrip，避免把 wine 自己队列上的
    * 事件取走。队列要活到 surface 销毁，绑在上面的 proxy 不能悬空。 */
   struct wl_event_queue *queue;

   /* 显式同步（可选）：合成器没广告这个全局时保持 NULL，present 回退到
    * "fifo/sw 下阻塞等 GPU"的老做法。surface_sync 是挂在 wl_surface 上的
    * set_acquire_fence 通道，一次 commit 最多带一个 fence。 */
   struct zwp_linux_explicit_synchronization_v1 *explicit_sync;
   struct zwp_linux_surface_synchronization_v1 *surface_sync;
};

struct wsi_winfusion_swapchain;

struct wsi_winfusion_image {
   struct wsi_image base;

   /* 回到所属 swapchain，release 回调里累加计数用。 */
   struct wsi_winfusion_swapchain *chain;

   struct AHardwareBuffer *ahb;
   struct wl_buffer *buffer;

   uint32_t stride;
   uint64_t size;
   uint64_t modifier;

   /* attach 之后到合成器 release 之前不能再拿来渲染。 */
   bool busy;

   /* 已排进 present 工作线程、还没完成 GPU 等待和 commit。
    * 主线程不能复用这张图，否则会和 worker 的 fence 等待打架。 */
   bool pending;

   /* 这张图最后一次被 attach 出去的序号，越小越老。池子占满时挑最小的
    * 那张复用：它提交得最早，最不可能正被合成器采样。 */
   uint64_t present_seq;
};

struct wsi_winfusion_swapchain {
   struct wsi_swapchain base;

   struct wsi_winfusion_surface *surface;
   struct wl_display *wl_display;
   struct wl_surface *wl_surface;
   struct zwp_winfusion_buffer_v1 *winfusion_buffer;
   /* wl_buffer 的 release 事件进的是 surface 那条队列，present 之后在这里
    * 把已排队的 release 事件处理掉，才能把 image 标回空闲。 */
   struct wl_event_queue *queue;

   VkExtent2D extent;
   uint32_t drm_format;

   /* 客户端在建 swapchain 时选的呈现模式，决定 acquire 要不要回压：
    *
    *   FIFO      —— acquire 在队列全忙时等合成器还图（真的回压）。
    *   MAILBOX   —— acquire 不停等，拿不到空闲图就复用最老的一张。
    *
    * 两种模式下 present 都是每帧照常提交，一帧都不跳过。只有这两个模式
    * 会被真正区分，其它取值按 MAILBOX 处理。原因见
    * wsi_winfusion_surface_get_present_modes() 的说明。 */
   VkPresentModeKHR present_mode;

   /* FIFO 的节流靠 frame 回调，而不是 wl_buffer.release：合成器在客户端下一次
    * commit 替换缓冲时就把上一块还回来，池子永远有空闲，光看 release 压不住
    * 帧率。wl_surface_frame() 的回调是合成器准备把这一帧上屏时才发，用它才能
    * 把产出压到 repaint 节奏上。
    *
    * fifo_frame 是尚未回调的那一个；fifo_ready 在回调里置真，acquire 靠它放行。
    * 建 swapchain 时先置真，否则第一帧会白等一个超时。 */
   bool fifo_ready;
   struct wl_callback *fifo_frame;

   /* 等 frame 回调超时的次数（窗口被遮挡、合成器不 repaint 时会增长）。 */
   uint64_t fifo_timeouts;

   /* image_count 只能用基类 struct wsi_swapchain::image_count。这里再定义一份
    * 会把它遮蔽掉：本文件内写的 chain->image_count 落到自己那份上，而
    * wsi_common_get_images()（也就是 vkGetSwapchainImagesKHR）读的是基类那份，
    * 于是张数永远报 0，DXVK 一张 image 都拿不到，随后整个 swapchain 作废。 */
   struct wsi_winfusion_image *images;
   uint32_t next_image;

   /* 最近一次真正 attach 出去的那张，只给诊断用。
    *
    * 注意 release 的节奏不由 present 决定：合成器每次 repaint 后把
    * surface->buffer_ref 从"可能被访问"降级时才发 wl_buffer.release
    * （weston_buffer_reference 里那个 busy_count == 0 判据），而 repaint 由
    * finish_frame_timer 按输出刷新率节流。所以合成器每秒最多还
    * 「刷新率」张图，客户端却按自己的速度提交，中间差额只能靠复用填。 */
   struct wsi_winfusion_image *submitted;

   /* acquire 时一张空闲图都找不到、只能硬复用最老那张的次数。
    *
    * 不垂直同步跑分时这是常态而不是故障：客户端 900 fps 提交，合成器
    * 120 Hz 还图，4 张的池子每 8 毫秒就被占满一次。这时用的是提交最早
    * 的那张，它最不可能还在被合成器采样。这个计数只在 trace 档每 512 次
    * 打一行，总量看销毁时那行汇总。 */
   uint64_t starved;

   /* 真正提交出去的帧数，在销毁时汇总。 */
   uint64_t submitted_count;

   /* present 等本帧 GPU 完成超时的次数。正常一直是 0；不为 0 说明 GPU 或驱动
    * 出现了长时间不返回的工作，那一帧是按"可能抽搐"的旧行为交出去的。 */
   uint64_t present_timeouts;

   /* 显式同步通道成立（合成器广告 + fence 导出成功）时用的是服务端等待，
    * 阻塞等待只在通道不可用时兜底，这里记一下实际走了哪条路，方便在设备上
    * 一眼确认新路径有没有生效。 */
   uint64_t fence_handovers;

   /* 单调递增的提交序号，给 image->present_seq 用。 */
   uint64_t present_count;

   /* 收到 wl_buffer.release 的次数。
    *
    * 这个数和 submitted_count 的比值就是 starve 的根源：释放速度和提交速度
    * 相当，说明池子周转得开，starve 只是短时抖动；释放速度明显低于提交速度，
    * 说明合成器（或 wine 的 wayland 事件线程）还图太慢，acquire 只能去复用
    * 正在被采样的图，帧率被隐式同步拖住。 */
   uint64_t release_count;

   /* 非 FIFO/sw 模式下，present 里的 GPU fence 等待可能让 CPU 阻塞到
    * GPU 完成（PanVK kbase 的 vkGetFenceFdKHR 会先在 CPU 等 fence）。
    * 把 export + commit 放到专用线程，主线程继续提交后续帧，合成器仍
    * 只在 GPU 完成后才收到 commit。镜像池最多 image_count 帧在飞。 */
   bool use_async_present;
   bool worker_started;
   bool worker_stop;
   bool lock_initialized;
   bool cond_initialized;
   pthread_t present_thread;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   uint32_t *pending_images;
   uint32_t pending_head;
   uint32_t pending_tail;
   uint32_t pending_count;
};

static void
winfusion_buffer_release(void *data, struct wl_buffer *buffer)
{
   struct wsi_winfusion_image *image = data;
   image->busy = false;
   image->chain->release_count++;
}

static const struct wl_buffer_listener winfusion_buffer_listener = {
   .release = winfusion_buffer_release,
};

/* 从 native handle 推导 AHB 的字节数与 DRM modifier。
 * Qualcomm 的 gralloc 在 int 区第一个位置放 'gmsm' 标记，第二个位置的
 * 0x08000000 位表示压缩分配。与合成器 winfusion_ahb_get_layout() 逐字一致，
 * 两边算出的 size / modifier 必须相同，否则协议校验会拒掉。 */
static bool
winfusion_ahb_get_layout(struct AHardwareBuffer *ahb, uint64_t *size, uint64_t *modifier)
{
   const native_handle_t *handle = AHardwareBuffer_getNativeHandle(ahb);
   const uint32_t qcom_magic = ('g' << 24) | ('m' << 16) | ('s' << 8) | 'm';
   struct stat statbuf;

   if (!handle || handle->numFds < 1)
      return false;

   if (fstat(handle->data[0], &statbuf) < 0 || statbuf.st_size <= 0)
      return false;

   *size = statbuf.st_size;

   /* 与合成器 winfusion_ahb_get_layout() 必须算出完全一样的 size / modifier。
    * 'gmsm' 只有 Qualcomm 的 gralloc 才有；Unisoc / Mali 之类没有，
    * 按线性处理，不能因此判失败。 */
   if (handle->numInts >= 2 &&
       (uint32_t)handle->data[handle->numFds] == qcom_magic)
      *modifier = (handle->data[handle->numFds + 1] & 0x08000000) ?
         DRM_FORMAT_MOD_QCOM_COMPRESSED : DRM_FORMAT_MOD_LINEAR;
   else
      *modifier = DRM_FORMAT_MOD_LINEAR;

   return true;
}

static bool
write_full(int fd, const void *buf, size_t len)
{
   const char *p = buf;
   while (len > 0) {
      ssize_t n = write(fd, p, len);
      if (n <= 0)
         return false;
      p += n;
      len -= n;
   }
   return true;
}

/* 把 AHB 的序列化 handle 经 socketpair 交给合成器，换回一个 wl_buffer。 */
static VkResult
wsi_winfusion_import_buffer(struct wsi_winfusion_swapchain *chain,
                            struct wsi_winfusion_image *image)
{
   const struct winfusion_ahb_socket_header header = {
      .magic = WINFUSION_AHB_SOCKET_MAGIC,
      .version = WINFUSION_AHB_SOCKET_VERSION,
      .width = chain->extent.width,
      .height = chain->extent.height,
      .format = chain->drm_format,
      .stride = image->stride,
      .size = image->size,
      .modifier = image->modifier,
   };
   /* 这块分配的格式与 usage 是判断「合成器能不能采样它」的仅有依据：
    * eglGetNativeClientBufferANDROID() 只收带 GPU_SAMPLED_IMAGE 的分配，
    * 缺了那一位它会静默返回 NULL。日志里带上这两个值，出问题时不用再猜。 */
   AHardwareBuffer_Desc desc = { 0 };
   int sock[2];

   if (image->ahb)
      AHardwareBuffer_describe(image->ahb, &desc);

   if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sock) < 0)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   if (!write_full(sock[0], &header, sizeof(header)) ||
       AHardwareBuffer_sendHandleToUnixSocket(image->ahb, sock[0]) != 0) {
      close(sock[0]);
      close(sock[1]);
      WF_WSI_ERR("import_buffer: header/handle relay failed (stride=%u size=%llu modifier=%#llx)",
              image->stride, (unsigned long long)image->size,
              (unsigned long long)image->modifier);
      return VK_ERROR_INITIALIZATION_FAILED;
   }
   close(sock[0]);

   image->buffer = zwp_winfusion_buffer_v1_import_buffer(
      chain->winfusion_buffer, (int32_t)chain->extent.width,
      (int32_t)chain->extent.height, chain->drm_format, sock[1]);
   close(sock[1]);

   if (!image->buffer) {
      WF_WSI_ERR("import_buffer: compositor rejected the buffer (stride=%u size=%llu modifier=%#llx)",
              image->stride, (unsigned long long)image->size,
              (unsigned long long)image->modifier);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* 每张 image 都要过一遍，同一个 swapchain 里 stride 与 modifier 都一样，
    * 所以只有第一张走 info，其余留在 trace。 */
   WF_WSI_LOG_AT(image == &chain->images[0] ? WF_LOG_INFO : WF_LOG_TRACE,
           "import_buffer: ok (stride=%u size=%llu modifier=%#llx "
           "ahb_format=%u ahb_usage=%#llx)",
           image->stride, (unsigned long long)image->size,
           (unsigned long long)image->modifier,
           desc.format, (unsigned long long)desc.usage);
   wl_buffer_add_listener(image->buffer, &winfusion_buffer_listener, image);
   image->busy = false;
   return VK_SUCCESS;
}

/* 建 image：走 mesa 现成的 AHB 路径（wsi_configure_ahardware_buffer_image
 * 已经按 WSI_IMAGE_TYPE_AHB 配好了 info）——先自己分配 AHardwareBuffer，
 * 再把它的原生句柄导进驱动当图像内存。方向与 mesa-bionic 一致，不赌
 * Adreno 的 AHB 导出能力，而且这些字段（num_planes / row_pitches）都由
 * 那边填好，这里只负责取给合成器用。 */
static VkResult
wsi_winfusion_create_ahb_image(struct wsi_winfusion_swapchain *chain,
                               struct wsi_winfusion_image *image)
{
   VkResult result = wsi_create_image(&chain->base, &chain->base.image_info,
                                      &image->base);
   if (result != VK_SUCCESS)
      return result;

   image->ahb = image->base.ahardware_buffer;
   if (image->ahb == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   AHardwareBuffer_Desc desc;
   AHardwareBuffer_describe(image->ahb, &desc);
   /* 目前只用 RGBA8888 系格式，每像素 4 字节；合成器也按 stride*4 校验。 */
   image->stride = desc.stride * 4;

   if (!winfusion_ahb_get_layout(image->ahb, &image->size, &image->modifier))
      return VK_ERROR_INVALID_EXTERNAL_HANDLE;

   return VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_support(VkIcdSurfaceBase *icd_surface,
                                  struct wsi_device *wsi_device,
                                  uint32_t queueFamilyIndex,
                                  VkBool32 *pSupported)
{
   *pSupported = VK_TRUE;
   /* mesa 的调用方还会再 and 上 queue_supports_blit，这里把它一并打出来：
    * 如果 mask 里有该队列族但仍然判假，说明 wsi 的入口没被调到。 */
   WF_WSI_LOG("get_support: family=%u, queue_family_count=%u, blit_mask=%#lx -> VK_TRUE",
           queueFamilyIndex, wsi_device->queue_family_count,
           (unsigned long)wsi_device->queue_supports_blit);
   return VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_capabilities2(VkIcdSurfaceBase *icd_surface,
                                        struct wsi_device *wsi_device,
                                        const void *info_next,
                                        VkSurfaceCapabilities2KHR *caps)
{
   VkSurfaceCapabilitiesKHR *c = &caps->surfaceCapabilities;

   c->minImageCount = 3;
   c->maxImageCount = 0;
   c->currentExtent.width = 0xffffffffu;
   c->currentExtent.height = 0xffffffffu;
   c->minImageExtent = (VkExtent2D){ 1, 1 };
   c->maxImageExtent = (VkExtent2D){ 4096, 4096 };
   c->maxImageArrayLayers = 1;
   c->supportedTransforms = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   c->currentTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
   c->supportedCompositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR |
                                VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR;
   c->supportedUsageFlags = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT;
   /* 这一版 vulkan_core.h 的 VkSurfaceCapabilitiesKHR 没有
    * supportedSurfaceCounters（那是 VK_EXT_surface_maintenance1 的字段）。 */
   return VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_formats(VkIcdSurfaceBase *surface,
                                  struct wsi_device *wsi_device,
                                  uint32_t *count,
                                  VkSurfaceFormatKHR *formats)
{
   /* 只报 R8G8B8A8：这台 Unisoc/Mali 的 gralloc 不提供 BGRA，申请 BGRA 会被
    * 归一化成 RGBA，合成器按 header 的 fourcc 校验 AHB 实际格式时会判不匹配。
    * DXVK 1.10 的 d3d9 对 X8R8G8B8 的首选也正好是 R8G8B8A8。 */
   const VkSurfaceFormatKHR supported[] = {
      { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   };
   const uint32_t n = ARRAY_SIZE(supported);

   if (formats == NULL) {
      *count = n;
      return VK_SUCCESS;
   }

   const uint32_t write = MIN2(*count, n);
   memcpy(formats, supported, write * sizeof(supported[0]));
   *count = write;
   return write < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_formats2(VkIcdSurfaceBase *surface,
                                   struct wsi_device *wsi_device,
                                   const void *info_next,
                                   uint32_t *count,
                                   VkSurfaceFormat2KHR *formats)
{
   /* 只报 R8G8B8A8：这台 Unisoc/Mali 的 gralloc 不提供 BGRA，申请 BGRA 会被
    * 归一化成 RGBA，合成器按 header 的 fourcc 校验 AHB 实际格式时会判不匹配。
    * DXVK 1.10 的 d3d9 对 X8R8G8B8 的首选也正好是 R8G8B8A8。 */
   const VkSurfaceFormatKHR supported[] = {
      { VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
   };
   const uint32_t n = ARRAY_SIZE(supported);

   if (formats == NULL) {
      *count = n;
      return VK_SUCCESS;
   }

   const uint32_t write = MIN2(*count, n);
   for (uint32_t i = 0; i < write; i++)
      formats[i].surfaceFormat = supported[i];
   *count = write;
   return write < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_present_modes(VkIcdSurfaceBase *surface,
                                        struct wsi_device *wsi_device,
                                        uint32_t *count,
                                        VkPresentModeKHR *modes)
{
   /* Vulkan 的呈现模式在 core 里有四个，这棵树另有两个 shared 扩展值
    * （SHARED_DEMAND_REFRESH / SHARED_CONTINUOUS_REFRESH），一共六个枚举。
    * 这里报三个，少报的那些不是没实现而是在 wayland 上无法诚实表达：
    *
    *   FIFO_KHR（必须支持）—— 客户端提交的帧排队，队列满就阻塞。合成器的
    *     repaint 本身就是按刷新率走的队列，用 wl_buffer.release 天然表达得
    *     出来，所以这个是实打实实现的（见 acquire 里的 FIFO 分支）。
    *   MAILBOX_KHR —— 队列只有一个槽，新帧覆盖还没上屏的旧帧，不回压。
    *     wayland 的 wl_surface 本来就只保留最后一次 attach 的缓冲，语义一致。
    *   IMMEDIATE_KHR —— 立即呈现、不回压。wayland 没有直接上屏的通道，但
    *     这个模式对客户端提出的要求只有两条：present 不阻塞、不排队。本实现
    *     两条都满足（queue_present 只 attach + commit 就返回），至于合成器
    *     什么时候采样，那是它自己的节拍，客户端本来也无权干预。所以它和
    *     MAILBOX 在本后端上是同一条代码路径，报出来不会误导客户端。
    *
    *     DXVK 的 pickPresentMode 在关垂直同步（syncInterval=0）时按
    *     [IMMEDIATE, MAILBOX] 顺序找。以前只报 MAILBOX，客户端请求 IMMEDIATE
    *     会落空，日志里看不出区别，反过来容易被当成"这个驱动不支持立刻呈现"。
    *     报出来之后客户端选中的值就是它请求的值。
    *
    *   FIFO_RELAXED_KHR —— 要求"错过垂直同步就立即显示"。这个无法表达：
    *     错过了就是等下一次 repaint，我们没有任何手段让它提前，报出来才是
    *     虚假声明。DXVK 开垂直同步（syncInterval!=0）时先找它，落空后按规范
    *     fallback 到 FIFO，正好拿到真回压。
    *   SHARED_* —— 要求把 swapchain image 直接当可见表面共享，跟本后端
    *     每帧 attach 一个 AHardwareBuffer 的模型不兼容。 */
   const VkPresentModeKHR supported[] = {
      VK_PRESENT_MODE_FIFO_KHR,
      VK_PRESENT_MODE_MAILBOX_KHR,
      VK_PRESENT_MODE_IMMEDIATE_KHR,
   };
   const uint32_t n = ARRAY_SIZE(supported);

   if (modes == NULL) {
      *count = n;
      return VK_SUCCESS;
   }

   const uint32_t write = MIN2(*count, n);
   memcpy(modes, supported, write * sizeof(supported[0]));
   *count = write;
   return write < n ? VK_INCOMPLETE : VK_SUCCESS;
}

static VkResult
wsi_winfusion_surface_get_present_rectangles(VkIcdSurfaceBase *surface,
                                             struct wsi_device *wsi_device,
                                             uint32_t *count,
                                             VkRect2D *rects)
{
   if (rects == NULL) {
      *count = 1;
      return VK_SUCCESS;
   }
   if (*count == 0)
      return VK_INCOMPLETE;

   rects[0].offset = (VkOffset2D){ 0, 0 };
   rects[0].extent = (VkExtent2D){ 0xffffffffu, 0xffffffffu };
   *count = 1;
   return VK_SUCCESS;
}

static VkResult
wsi_winfusion_swapchain_destroy(struct wsi_swapchain *drv_chain,
                                const VkAllocationCallbacks *pAllocator)
{
   struct wsi_winfusion_swapchain *chain = (struct wsi_winfusion_swapchain *)drv_chain;

   if (chain->worker_started) {
      pthread_mutex_lock(&chain->lock);
      chain->worker_stop = true;
      pthread_cond_broadcast(&chain->cond);
      pthread_mutex_unlock(&chain->lock);
      pthread_join(chain->present_thread, NULL);
      chain->worker_started = false;
   }
   if (chain->cond_initialized) {
      pthread_cond_destroy(&chain->cond);
      chain->cond_initialized = false;
   }
   if (chain->lock_initialized) {
      pthread_mutex_destroy(&chain->lock);
      chain->lock_initialized = false;
   }
   if (chain->pending_images != NULL) {
      vk_free2(&drv_chain->alloc, pAllocator, chain->pending_images);
      chain->pending_images = NULL;
   }

   /* 还挂着的 frame 回调属于这个 surface，swapchain 先走时要自己销掉，
    * 否则它会在 chain 释放之后才回调。 */
   if (chain->fifo_frame != NULL) {
      wl_callback_destroy(chain->fifo_frame);
      chain->fifo_frame = NULL;
   }

   /* 一行看完这局怎么跑的，四个计数器都在 info 档，所以逐帧与逐张的行
    * 都能安心留在 trace 档。throttle timeouts 也在这里汇总，节流超时那行
    * 降不降级都不丢信息。 */
   WF_WSI_LOG("destroy: enter, %u images, submitted %llu frames, released %llu, "
           "starved %llu, fence handovers %llu, fence timeouts %llu, "
           "throttle timeouts %llu",
           chain->base.image_count, (unsigned long long)chain->submitted_count,
           (unsigned long long)chain->release_count,
           (unsigned long long)chain->starved,
           (unsigned long long)chain->fence_handovers,
           (unsigned long long)chain->present_timeouts,
           (unsigned long long)chain->fifo_timeouts);

   for (uint32_t i = 0; chain->images != NULL && i < chain->base.image_count; i++) {
      struct wsi_winfusion_image *image = &chain->images[i];
      WF_WSI_TRACE("destroy: image %u (buffer=%p)", i, (void *)image->buffer);
      if (image->buffer) {
         wl_buffer_destroy(image->buffer);
         WF_WSI_TRACE("destroy: image %u wl_buffer destroyed", i);
      }
      /* wsi_destroy_image 自己会 release AHardwareBuffer（__TERMUX__ 分支），
       * 这里不要再动 image->ahb，否则重复 release。 */
      WF_WSI_TRACE("destroy: image %u releasing vk resources (image=%p memory=%p)",
              i, (void *)image->base.image, (void *)image->base.memory);
      wsi_destroy_image(drv_chain, &image->base);
      WF_WSI_TRACE("destroy: image %u done", i);
   }

   WF_WSI_TRACE("destroy: images released");
   vk_free2(&drv_chain->alloc, pAllocator, chain->images);
   WF_WSI_TRACE("destroy: images array freed, finishing");
   wsi_swapchain_finish(drv_chain);
   WF_WSI_TRACE("destroy: finish done, freeing chain");
   vk_free2(&drv_chain->alloc, pAllocator, chain);
   WF_WSI_TRACE("destroy: done");
   return VK_SUCCESS;
}

static struct wsi_image *
wsi_winfusion_swapchain_get_image(struct wsi_swapchain *drv_chain, uint32_t index)
{
   struct wsi_winfusion_swapchain *chain = (struct wsi_winfusion_swapchain *)drv_chain;
   if (index >= chain->base.image_count)
      return NULL;
   return &chain->images[index].base;
}

/* 需不需要按 repaint 节奏压住产出。
 *
 * FIFO 自然要压。MESA_VK_WSI_DEBUG=sw 也要压：标准桌面上的 sw 是"软件 WSI"，
 * 缓冲换成 wl_shm、由合成器按 repaint 还图，于是表现为锁刷新率；本后端的缓冲
 * 是 AHB，没有那个副作用，只加了一个"present 前等 GPU fence"，既不同步也掉帧。
 * 这里把 sw 显式当成"要垂直同步"，和桌面上看到的行为对齐，也让这个环境变量在
 * 本后端不再是半截子效果。 */
static inline bool
wsi_winfusion_wants_throttle(const struct wsi_winfusion_swapchain *chain)
{
   return chain->present_mode == VK_PRESENT_MODE_FIFO_KHR ||
          chain->base.wsi->sw;
}

/* 合成器把这个带 frame 回调的 commit 真正上屏时才会走到这里，等价于一次
 * 垂直同步信号。回调是一次性的，销毁后置空，下一次 present 再申请新的。 */
static void
wsi_winfusion_frame_done(void *data, struct wl_callback *callback, uint32_t time)
{
   struct wsi_winfusion_swapchain *chain = data;

   (void)time;
   wl_callback_destroy(callback);
   /* 只清自己那一份：acquire 超时放行后再 present 会挂新的回调，迟到的旧回调
    * 不能把新指针抹掉。 */
   if (chain->fifo_frame == callback)
      chain->fifo_frame = NULL;
   chain->fifo_ready = true;
}

static const struct wl_callback_listener wsi_winfusion_frame_listener = {
   .done = wsi_winfusion_frame_done,
};

/* 等这一帧的 GPU 工作做完，见 queue_present 里的说明。
 *
 * 只在设备真出错时返回 false。注意 fences[] 是 wsi_common 在第一次 present 时
 * 才逐项创建的，空句柄代表"这张图还没有在飞的提交"，直接放行。 */
static bool
wsi_winfusion_wait_frame_done(struct wsi_winfusion_swapchain *chain,
                              uint32_t image_index)
{
   VkFence fence;
   VkResult result;

   if (chain->base.fences == NULL || image_index >= chain->base.image_count)
      return true;

   fence = chain->base.fences[image_index];
   if (fence == VK_NULL_HANDLE)
      return true;

   result = chain->base.wsi->WaitForFences(chain->base.device, 1, &fence,
                                           true, WF_PRESENT_WAIT_NS);
   if (result == VK_SUCCESS)
      return true;

   if (result == VK_TIMEOUT) {
      /* 每 512 次一档输出：正常轮转时一次都进不来，不会产生任何写盘。 */
      if ((++chain->present_timeouts & 511) == 1)
         WF_WSI_LOG("present: fence of image %u not signalled in %llu ms "
                 "(timeouts %llu), presenting anyway",
                 image_index, WF_PRESENT_WAIT_NS / 1000000ull,
                 (unsigned long long)chain->present_timeouts);
      return true;
   }

   return false;
}

/* 把"这一帧画完了"导出成一个 sync_file，交给合成器在 GPU 侧等待。
 *
 * 用的是 wsi_common 在这次 present 里刚提交的那次 submit 的 fence：它 wait 了
 * 客户端的 present semaphore，有信号就等于这一帧的渲染完成。
 *
 * 导出带 copy transference（payload 搬进 fd），mesa 在 vkGetFenceFdKHR 末尾会
 * 调 vk_fence_reset_temporary() 把这个临时 payload 销毁，于是这个 fence 回到
 * 提交前的状态、且**再也不会被任何东西信号**。留着它没有任何用处（等不到信号、
 * 也没法复用），直接销毁、槽位置空，wsi_common 下次会给这张图重建一个。
 *
 * 销毁是安全的：临时 payload 已经被销毁，fence 手里没有内核对象了，
 * vk_fence_destroy() 里也只是 reset_temporary + free，不会再碰那次提交。
 *
 * 拿不到返回 -1，调用方自己决定是阻塞兜底还是照旧提交。 */
static int
wsi_winfusion_export_frame_fence(struct wsi_winfusion_swapchain *chain,
                                 uint32_t image_index)
{
   const struct wsi_device *wsi = chain->base.wsi;
   VkFenceGetFdInfoKHR info;
   VkFence fence;
   int fd = -1;

   if (chain->base.fences == NULL || image_index >= chain->base.image_count)
      return -1;
   if (wsi->GetFenceFdKHR == NULL)
      return -1;

   fence = chain->base.fences[image_index];
   if (fence == VK_NULL_HANDLE)
      return -1;

   info = (VkFenceGetFdInfoKHR) {
      .sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR,
      .fence = fence,
      .handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
   };

   VkResult result = wsi->GetFenceFdKHR(chain->base.device, &info, &fd);

   /* Exporting a SYNC_FD fence has copy transference and resets the fence
    * payload, even when the driver returns fd == -1 after waiting on the CPU
    * (software sync types such as PanVK kbase do exactly this).  The fence in
    * the swapchain slot can therefore never be waited on again.  Always
    * destroy it and clear the slot so wsi_common creates a fresh fence on the
    * next use; otherwise the next present of this image blocks forever in
    * WaitForFences. */
   wsi->DestroyFence(chain->base.device, fence, &chain->base.alloc);
   chain->base.fences[image_index] = VK_NULL_HANDLE;

   if (result != VK_SUCCESS || fd < 0)
      return -1;

   return fd;
}

static VkResult
wsi_winfusion_commit_present(struct wsi_winfusion_swapchain *chain,
                             uint32_t image_index)
{
   struct wsi_winfusion_image *image = &chain->images[image_index];

   if (image->buffer == NULL)
      return VK_ERROR_OUT_OF_DATE_KHR;

   /* 让"这一帧画完了"这件事传到合成器，但**不要在客户端等**。
    *
    * 这块 AHB 没有隐式 fence（AHARDWAREBUFFER 不携带它，本后端也没有
    * dma-buf 导出可挂 fence 的路径），所以合成器一旦拿到 wl_buffer 就会直接
    * 采样。而客户端在 vkQueuePresentKHR 之前就已经把渲染提交出去了，此刻
    * GPU 通常还在写这幅图：
    *
    *   - GPU 队列有积压（3D 满载）时，合成器的 draw 排在客户端渲染之后，
    *     顺序碰巧是对的，画面正常；
    *   - GPU 队列空（静态场景、CPU 慢的设备）时，合成器的 draw 立刻执行，
    *     采到的是这幅图上一次的内容，以及正在被改写中的中间状态。weston 是
    *     合成不是扫描输出，所以不出现横线撕裂，而是整帧内容半新半旧——
    *     表现为模型和 2D 一起"抽搐"，且概率性出现。
    *
    * 正解是把完成信号交给合成器，让它**在 GPU 上**等：weston 的 gl-renderer
    * 会把 acquire fence 包成 EGL_ANDROID_native_fence_sync 再 eglWaitSync，
    * CPU 一个字节都不阻塞，所以既不抽搐也不掉帧。这里用的就是 wsi_common 刚
    * 提交的那次 submit 的 fence（它 wait 了客户端的 present semaphore）。
    *
    * 只有这条通道不可用时（合成器没广告 zwp_linux_explicit_synchronization_v1，
    * 或者这个 fence 导不出 fd）才退回"客户端阻塞等待"，而且只在需要节拍的模式
    * 下等：fifo / WSI_DEBUG=sw。其它模式保持旧行为（不等，可能抽搐），
    * 因为阻塞等待会把 CPU 和 GPU 串行化，代价是整帧的 CPU 时间。 */
   if (chain->surface->surface_sync != NULL) {
      int fence_fd = wsi_winfusion_export_frame_fence(chain, image_index);

      if (fence_fd >= 0) {
         zwp_linux_surface_synchronization_v1_set_acquire_fence(
            chain->surface->surface_sync, fence_fd);
         /* 发完必须自己 close。wl_proxy_marshal_flags 处理 fd 参数时会先在
          * wl_closure_marshal 里 wl_os_dupfd_cloexec() 复制一份，把复制出来的
          * 那个交给 sendmsg，发完由 close_fds(&connection->fds_out) 关掉。
          * 我们手里这个 fd 从头到尾没人接手，只有调用方能关。
          *
          * 不关就是每 present 泄漏一个 sync_file：60 fps 下一分钟三千多个，
          * 进程 fd 表很快耗尽，之后 wayland 连请求都发不出去，表现为合成器
          * 失联、画面冻住。
          *
          * 合成器不受影响：它经 recvmsg 拿到的是内核按 SCM_RIGHTS 新开的
          * 描述符，与我们这个 fd 没有所有权关系；weston 的
          * linux_surface_synchronization_set_acquire_fence 用 fd_update() 收下，
          * 按 surface 生命周期释放。
          *
          * 与 mesa 的 wsi_common_wayland.c、weston 的 simple-dmabuf-egl.c 用法
          * 一致：两处都是 set_acquire_fence 之后立刻 close。 */
         close(fence_fd);
         chain->fence_handovers++;
      } else if (wsi_winfusion_wants_throttle(chain)) {
         if (!wsi_winfusion_wait_frame_done(chain, image_index))
            return VK_ERROR_DEVICE_LOST;
      }
   } else if (wsi_winfusion_wants_throttle(chain)) {
      if (!wsi_winfusion_wait_frame_done(chain, image_index))
         return VK_ERROR_DEVICE_LOST;
   }

   /* 每帧都提交，不做"合成器还忙就跳过"的合并。
    *
    * 这里曾经做过 MAILBOX 式的跳过（上一帧还 busy 就不 attach），结果是
    * 画面只剩 1.9 fps，而 DXVK 那边照样报 1000+ fps。
    *
    * 原因是 weston 的 repaint 是 damage 驱动的：客户端不 commit 就没有
    * damage，weston_surface_schedule_repaint() 遇到 WESTON_SURFACE_CLEAN
    * 直接返回，合成器根本不 repaint；不 repaint 就不发 wl_buffer.release，
    * 上一帧于是永远 busy，下一帧继续跳过——一个自我强化的死循环，只有
    * 兜底的强制提交能打破，于是每秒一两帧。
    *
    * 所以 MAILBOX 的正确做法是"每帧都交，交得比合成器快就自然会覆盖"，
    * 丢帧是合成器按刷新率采样造成的，不是客户端能提前判断的。 */

   wl_surface_attach(chain->wl_surface, image->buffer, 0, 0);
   wl_surface_damage(chain->wl_surface, 0, 0,
                     (int32_t)chain->extent.width, (int32_t)chain->extent.height);
   /* FIFO 时在 commit 之前挂一个 frame 回调：合成器把这次 commit 真正上屏时
    * 才回调，acquire 用它把产出压到 repaint 节奏。必须在 commit 之前申请，
    * 回调才对应这一帧。异步 present 只用于非节流模式，不会走到这里。 */
   if (wsi_winfusion_wants_throttle(chain)) {
      if (chain->fifo_frame != NULL)
         wl_callback_destroy(chain->fifo_frame);
      chain->fifo_ready = false;
      chain->fifo_frame = wl_surface_frame(chain->wl_surface);
      wl_callback_add_listener(chain->fifo_frame, &wsi_winfusion_frame_listener,
                               chain);
   }
   wl_surface_commit(chain->wl_surface);
   /* 不在这里等合成器：flush 一下把请求推出去，release 事件回来时清 busy。 */
   wl_display_flush(chain->wl_display);

   return VK_SUCCESS;
}

static void *
wsi_winfusion_present_thread(void *data)
{
   struct wsi_winfusion_swapchain *chain = data;

   for (;;) {
      uint32_t image_index;
      VkResult result;

      pthread_mutex_lock(&chain->lock);
      while (chain->pending_count == 0 && !chain->worker_stop)
         pthread_cond_wait(&chain->cond, &chain->lock);
      if (chain->worker_stop) {
         pthread_mutex_unlock(&chain->lock);
         break;
      }

      image_index = chain->pending_images[chain->pending_head];
      chain->pending_head =
         (chain->pending_head + 1) % chain->base.image_count;
      chain->pending_count--;
      pthread_mutex_unlock(&chain->lock);

      result = wsi_winfusion_commit_present(chain, image_index);
      if (result != VK_SUCCESS)
         WF_WSI_ERR("present worker: commit image %u failed, VkResult %d",
                    image_index, result);

      pthread_mutex_lock(&chain->lock);
      chain->images[image_index].pending = false;
      pthread_cond_broadcast(&chain->cond);
      pthread_mutex_unlock(&chain->lock);
   }

   return NULL;
}

static VkResult
wsi_winfusion_swapchain_acquire_next_image(struct wsi_swapchain *drv_chain,
                                           const VkAcquireNextImageInfoKHR *info,
                                           uint32_t *image_index)
{
   struct wsi_winfusion_swapchain *chain = (struct wsi_winfusion_swapchain *)drv_chain;

   WF_WSI_TRACE("acquire: next_image=%u", chain->next_image);

   /* wine 的 wayland 线程读 socket 时会把属于本队列的 release 事件排进来，
    * 这里只做「已排队事件的派发」，不碰 socket，不会和它抢读。
    * 显示端断开时返回值无意义，直接忽略。 */
   (void)wl_display_dispatch_queue_pending(chain->wl_display, chain->queue);

   /* FIFO：先等上一帧被合成器取走。这才是垂直同步——wl_buffer.release 不行，
    * 合成器在下一次 commit 替换缓冲时就还图，池子永远有空闲，压不住帧率。
    *
    * 轮询用 dispatch_queue_pending 而不是 dispatch_queue：wine 的 wayland
    * 线程在读同一个 socket，直接 dispatch 会两边抢读，读乱的一方丢事件。
    * 超时也放行，窗口被遮挡/最小化时合成器不发 frame 回调，不能把客户端卡死。 */
   if (wsi_winfusion_wants_throttle(chain) && !chain->fifo_ready) {
      uint32_t fifo_waited_us = 0;

      while (!chain->fifo_ready && fifo_waited_us < WF_FIFO_WAIT_US) {
         usleep(WF_FIFO_POLL_US);
         fifo_waited_us += WF_FIFO_POLL_US;
         (void)wl_display_dispatch_queue_pending(chain->wl_display, chain->queue);
      }
      if (!chain->fifo_ready) {
         chain->fifo_ready = true;
         if ((++chain->fifo_timeouts & 511) == 1)
            WF_WSI_LOG("acquire: no frame callback in %u us, releasing throttle "
                    "(timeouts %llu)", WF_FIFO_WAIT_US,
                    (unsigned long long)chain->fifo_timeouts);
      }
   }

   uint32_t waited_us = 0;
   uint32_t oldest = 0;
   bool have_oldest = false;

   for (;;) {
      pthread_mutex_lock(&chain->lock);
      for (uint32_t i = 0; i < chain->base.image_count; i++) {
         const uint32_t index = (chain->next_image + i) % chain->base.image_count;
         if (chain->images[index].busy || chain->images[index].pending)
            continue;

         chain->next_image = (index + 1) % chain->base.image_count;
         pthread_mutex_unlock(&chain->lock);
         *image_index = index;
         return VK_SUCCESS;
      }

      /* 找一张没有排进 present worker 的 image。它可能还被合成器采样（busy），
       * 但至少 worker 已经不再持有它的 fence；非 FIFO 模式下可以按老规矩复用。
       * 全部都在 worker 队列里时没有这种候选，只能等 worker 腾出一张。 */
      oldest = 0;
      have_oldest = false;
      for (uint32_t i = 0; i < chain->base.image_count; i++) {
         if (chain->images[i].pending)
            continue;
         if (!have_oldest ||
             chain->images[i].present_seq < chain->images[oldest].present_seq) {
            oldest = i;
            have_oldest = true;
         }
      }
      pthread_mutex_unlock(&chain->lock);

      /* 一张空闲的都没有。
       *
       * FIFO 的语义是「每一帧都要显示，队列满就等」：合成器还缓冲的频率
       * 就是它的 repaint 频率，客户端必须被回压到这个节奏上，否则只能去
       * 复用合成器正在读的那张。所以 FIFO 在这里等，其它模式直接往下走
       * 到复用分支，保持不回压。
       *
       * 等不到就退化成复用（宁可撕裂，也不让主循环永久卡死）。 */
      if (chain->present_mode != VK_PRESENT_MODE_FIFO_KHR && have_oldest)
         break;
      if (chain->present_mode == VK_PRESENT_MODE_FIFO_KHR &&
          waited_us >= WF_FIFO_WAIT_US) {
         if (have_oldest)
            break;
         oldest = 0;
         have_oldest = true;
         break;
      }

      usleep(WF_FIFO_POLL_US);
      waited_us += WF_FIFO_POLL_US;
      (void)wl_display_dispatch_queue_pending(chain->wl_display, chain->queue);
   }

   /* 全部在合成器手里：复用提交最早的那张，宁可撕裂也不阻塞主循环。
    *
    * 不开垂直同步时这是常态，所以它归 trace 档：默认一个字都不写，抬到
    * trace 也只按 512 次一档。总量看销毁时那行汇总。 */
   if ((++chain->starved & 511) == 1) {
      WF_WSI_TRACE("acquire: no free image, reusing %u (starved %llu times)",
              oldest, (unsigned long long)chain->starved);
   }
   *image_index = oldest;
   chain->next_image = (oldest + 1) % chain->base.image_count;
   return VK_SUCCESS;
}

static VkResult
wsi_winfusion_swapchain_queue_present(struct wsi_swapchain *drv_chain,
                                      uint32_t image_index,
                                      uint64_t present_id,
                                      const VkPresentRegionKHR *damage)
{
   struct wsi_winfusion_swapchain *chain = (struct wsi_winfusion_swapchain *)drv_chain;

   WF_WSI_TRACE("present: image %u", image_index);

   if (image_index >= chain->base.image_count)
      return VK_ERROR_OUT_OF_DATE_KHR;

   struct wsi_winfusion_image *image = &chain->images[image_index];
   if (!image->buffer)
      return VK_ERROR_OUT_OF_DATE_KHR;

   if (chain->use_async_present) {
      pthread_mutex_lock(&chain->lock);
      while (!chain->worker_stop &&
             (chain->images[image_index].pending ||
              chain->pending_count >= chain->base.image_count)) {
         pthread_cond_wait(&chain->cond, &chain->lock);
      }
      if (chain->worker_stop) {
         pthread_mutex_unlock(&chain->lock);
         return VK_ERROR_OUT_OF_DATE_KHR;
      }

      image->busy = true;
      image->present_seq = ++chain->present_count;
      image->pending = true;
      chain->pending_images[chain->pending_tail] = image_index;
      chain->pending_tail =
         (chain->pending_tail + 1) % chain->base.image_count;
      chain->pending_count++;
      chain->submitted = image;
      chain->submitted_count++;
      pthread_cond_signal(&chain->cond);
      pthread_mutex_unlock(&chain->lock);
      return VK_SUCCESS;
   }

   VkResult result = wsi_winfusion_commit_present(chain, image_index);
   if (result != VK_SUCCESS)
      return result;

   image->busy = true;
   image->present_seq = ++chain->present_count;
   chain->submitted = image;
   chain->submitted_count++;
   return VK_SUCCESS;
}

/* create_swapchain 被同一个不支持格式反复重建的次数，只用于限频。
 * 多线程同时建 swapchain 时最坏是计数偏几，不影响正确性。 */
static uint64_t wf_unsupported_formats;

static VkResult
wsi_winfusion_swapchain_create(VkIcdSurfaceBase *icd_surface,
                               VkDevice device,
                               struct wsi_device *wsi_device,
                               const VkSwapchainCreateInfoKHR *pCreateInfo,
                               const VkAllocationCallbacks *pAllocator,
                               struct wsi_swapchain **swapchain)
{
   struct wsi_winfusion_surface *surface = (struct wsi_winfusion_surface *)icd_surface;
   struct wsi_winfusion_swapchain *chain;
   VkResult result;

   WF_WSI_LOG("create_swapchain: %ux%u format=%u minImageCount=%u",
           pCreateInfo->imageExtent.width, pCreateInfo->imageExtent.height,
           (unsigned)pCreateInfo->imageFormat, pCreateInfo->minImageCount);

   if (surface->winfusion_buffer == NULL)
      return VK_ERROR_SURFACE_LOST_KHR;

   chain = vk_zalloc2(&wsi_device->instance_alloc, pAllocator, sizeof(*chain), 8,
                      VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (chain == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   chain->surface = surface;
   chain->wl_display = surface->base.display;
   chain->wl_surface = surface->base.surface;
   chain->winfusion_buffer = surface->winfusion_buffer;
   chain->queue = surface->queue;
   chain->extent = pCreateInfo->imageExtent;
   /* 走 helper 而不是直接抄 pCreateInfo->presentMode。MESA_VK_WSI_PRESENT_MODE
    * 的覆盖逻辑在 wsi_swapchain_get_present_mode() 里（wsi_common.c:594），
    * wayland / x11 / headless / display 四个后端都调它，只有本后端以前是直接
    * 抄客户端请求值 —— 于是那个环境变量在 winfusion 上等于没写，想让客户端
    * 强制垂直同步只剩「应用自己开 vsync」一条路。 */
   chain->present_mode = wsi_swapchain_get_present_mode(wsi_device, pCreateInfo);
   /* 建完还没有任何帧在飞，直接放行；否则第一帧会白等一个完整超时。 */
   chain->fifo_ready = true;
   /* 私有协议的 format 参数是 DRM fourcc，必须与 AHB 的实际字节序一致：
    * R8G8B8A8 小端是 R,G,B,A，对应 DRM_FORMAT_ABGR8888，合成器那张表也是
    * 这么反查回 AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM 的。B8G8R8A8 保留
    * ARGB8888 的映射，供 gralloc 支持 BGRA 的设备使用。
    *
    * _SRGB 与 _UNORM 落到同一个 fourcc 是刻意为之，不是漏了分支：AHB 的
    * format 只能表达位宽与通道序，sRGB 编码在协议里没有承载字段（见上方
    * WINFUSION_AHB_SOCKET_MAGIC 那段）。合成器走 EGLImage 采样，也不做
    * sRGB 解码，两端都按 UNORM 解释同一块内存，二者在本后端本来就是同一
    * 件事。 */
   switch (pCreateInfo->imageFormat) {
   case VK_FORMAT_R8G8B8A8_UNORM:
   case VK_FORMAT_R8G8B8A8_SRGB:
      chain->drm_format = DRM_FORMAT_ABGR8888;
      break;
   case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_B8G8R8A8_SRGB:
      chain->drm_format = DRM_FORMAT_ARGB8888;
      break;
   default:
      /* 以前这里是静默拒绝，现场很难查：zink 经 kopper 建 swapchain 用的
       * imageFormat 来自 EGLConfig 的 native visual，weston 的 shm 格式表
       * 里有 2101010 系时，老程序一句 "cColorBits=32、mask 全 0" 的
       * wglChoosePixelFormat 就能命中 10bit config，于是这里收到
       * VK_FORMAT_A2R10G10B10_UNORM_PACK32，拒绝后 kopper 只把失败返回给
       * wine，表象是黑屏但帧率照跑，日志里一个字都没有。拒绝保持不变，
       * 把原因打出来；源头过滤见 projects/mesa 0010
       * （0010-egl-wayland-swrast-8888-configs.patch 把 kopper 的 config 收成
       * 只剩 8888，正常情况下这条拒绝路径就不会再被走到）。
       *
       * 同一个不支持的格式会被应用反复重试（kopper 拿不到 swapchain 就每帧
       * 重建一次），所以按 512 次一档限流。计数必须是文件级的，挂在 chain 上
       * 拦不住重建。 */
      if ((++wf_unsupported_formats & 511) == 1)
         WF_WSI_ERR("create_swapchain: unsupported imageFormat %u, "
                    "rejecting (only 8-bit RGBA/BGRA is presentable) "
                    "(seen %llu times)",
                    (unsigned)pCreateInfo->imageFormat,
                    (unsigned long long)wf_unsupported_formats);
      vk_free2(&wsi_device->instance_alloc, pAllocator, chain);
      return VK_ERROR_FORMAT_NOT_SUPPORTED;
   }

   /* 用 AHB 类型：configure_image 会走 wsi_configure_ahardware_buffer_image，
    * 按真实的 AHB 能力补全 image_info（格式、usage、create_mem 回调）。 */
   const struct wsi_base_image_params image_params = {
      .image_type = WSI_IMAGE_TYPE_AHB,
   };

   result = wsi_swapchain_init(wsi_device, &chain->base, device, pCreateInfo,
                               &image_params, pAllocator);
   if (result != VK_SUCCESS) {
      vk_free2(&wsi_device->instance_alloc, pAllocator, chain);
      return result;
   }

   chain->base.destroy = wsi_winfusion_swapchain_destroy;
   chain->base.get_wsi_image = wsi_winfusion_swapchain_get_image;
   chain->base.acquire_next_image = wsi_winfusion_swapchain_acquire_next_image;
   chain->base.queue_present = wsi_winfusion_swapchain_queue_present;
   chain->base.wait_for_present = NULL;
   chain->base.release_images = NULL;
   chain->base.set_present_mode = NULL;
   chain->use_async_present = !wsi_winfusion_wants_throttle(chain);

   /* blit 模式下落地的那块 AHB 固定是 RGBA（合成器只按 RGBA 消费它，见
    * wsi_common_ahardware_buffer.c），客户端要的其它格式由 present 时的
    * vkCmdBlitImage 转换。header 里的 fourcc 必须跟着 AHB 实际是什么，
    * 不能还按客户端请求的格式写，否则声明的字节序与实际相反。 */
   if (chain->base.blit.type == WSI_SWAPCHAIN_IMAGE_BLIT)
      chain->drm_format = DRM_FORMAT_ABGR8888;

   /* 张数必须与下面真正建出来的张数一致：acquire 用 image_count 取模，
    * 只建 minImageCount 张而记着 3 会读到没初始化的项。
    *
    * 这里给得比客户端要的多。实测（632x446、4 张、862 fps 提交）acquire 有
    * 七成拿不到空闲图：合成器按 120 Hz repaint 才还图，客户端每 8 ms 能提交
    * 七帧，池子必然长期占满，只能去复用合成器正在采样的那张，Mali 驱动于是
    * 隐式同步等待，渲染变慢、starve 更多——一个自己拖慢自己的环。
    *
    * 多出来的几张不改变"合成器 120 Hz 才还一张"这个事实，但把池子的深度从
    * 4 帧（约 4.6 ms）拉到 8 帧（约 9.2 ms），足够吸收还图链路上的延迟
    * （合成器 repaint 节拍 + wine 的 wayland 线程读 socket + 我们派发），
    * 复用正在被读的图的次数随之下降。
    *
    * VkSwapchainCreateInfoKHR 允许驱动创建多于 minImageCount 的图像，应用必须
    * 用 vkGetSwapchainImagesKHR 查实际数量——DXVK 正是按返回的数量建
    * view 和 framebuffer。多占的内存是每张 width*height*4 字节。 */
   chain->base.image_count = MAX2(pCreateInfo->minImageCount, WF_MIN_IMAGE_COUNT);
   chain->images = vk_zalloc2(&wsi_device->instance_alloc, pAllocator,
                              chain->base.image_count * sizeof(*chain->images), 8,
                              VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (chain->images == NULL) {
      chain->base.image_count = 0;
      wsi_swapchain_finish(&chain->base);
      vk_free2(&wsi_device->instance_alloc, pAllocator, chain);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }

   /* 还没建出来的那张（中途失败时剩下的）也要有可销毁的初值：
    * wsi_destroy_image 会按 dma_buf_fd >= 0 去 close()，zalloc 出来的 0
    * 会把进程的 stdin 关掉。wsi_create_image 自己也会置 -1，这里只是把
    * 从未走到那一步的项补齐。 */
   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      chain->images[i].chain = chain;
      chain->images[i].base.dma_buf_fd = -1;
      for (uint32_t j = 0; j < WSI_ES_COUNT; j++)
         chain->images[i].base.explicit_sync[j].fd = -1;
   }

   for (uint32_t i = 0; i < chain->base.image_count; i++) {
      result = wsi_winfusion_create_ahb_image(chain, &chain->images[i]);
      if (result != VK_SUCCESS)
         goto fail;
      result = wsi_winfusion_import_buffer(chain, &chain->images[i]);
      if (result != VK_SUCCESS)
         goto fail;
   }

   {
      int ret = pthread_mutex_init(&chain->lock, NULL);
      if (ret != 0) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }
      chain->lock_initialized = true;

      ret = pthread_cond_init(&chain->cond, NULL);
      if (ret != 0) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }
      chain->cond_initialized = true;
   }

   if (chain->use_async_present) {
      int ret;

      chain->pending_images = vk_zalloc2(
         &wsi_device->instance_alloc, pAllocator,
         chain->base.image_count * sizeof(*chain->pending_images), 8,
         VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
      if (chain->pending_images == NULL) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }

      ret = pthread_create(&chain->present_thread, NULL,
                           wsi_winfusion_present_thread, chain);
      if (ret != 0) {
         result = VK_ERROR_OUT_OF_HOST_MEMORY;
         goto fail;
      }
      chain->worker_started = true;
   }

   WF_WSI_LOG("create_swapchain: ok, %u images, blit_type=%d format=%u drm_format=%#x "
           "present_mode=%d (%s)",
           chain->base.image_count, (int)chain->base.blit.type,
           (unsigned)pCreateInfo->imageFormat, chain->drm_format,
           (int)chain->present_mode,
           chain->present_mode == VK_PRESENT_MODE_FIFO_KHR ? "fifo, will block" :
           chain->present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate, no backpressure" :
           chain->present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox, presents every frame" :
           "unsupported, treated as mailbox");
   *swapchain = (struct wsi_swapchain *)chain;
   return VK_SUCCESS;

fail:
   WF_WSI_ERR("create_swapchain: failed, VkResult %d", result);
   wsi_winfusion_swapchain_destroy(&chain->base, pAllocator);
   return result;
}

/* wsi_device->wsi[] 是 struct wsi_interface *（非 const），所以这里不能加
 * const 限定，否则赋值处报 discards qualifiers。 */
static struct wsi_interface wsi_winfusion_interface = {
   .get_support = wsi_winfusion_surface_get_support,
   .get_capabilities2 = wsi_winfusion_surface_get_capabilities2,
   .get_formats = wsi_winfusion_surface_get_formats,
   .get_formats2 = wsi_winfusion_surface_get_formats2,
   .get_present_modes = wsi_winfusion_surface_get_present_modes,
   .get_present_rectangles = wsi_winfusion_surface_get_present_rectangles,
   .create_swapchain = wsi_winfusion_swapchain_create,
};

/* 读一次 WF_WSI_LOG_LEVEL。放在 init 是因为它是本后端最早的入口，之后才轮到
 * surface 与 swapchain；等级在设备生命周期内不再变。 */
static void
wsi_winfusion_read_log_level(void)
{
   const char *level = getenv("WF_WSI_LOG_LEVEL");

   wf_log_level = WF_LOG_INFO;
   if (level != NULL) {
      for (unsigned i = 0; i < ARRAY_SIZE(wf_log_level_names); i++) {
         if (strcmp(level, wf_log_level_names[i]) == 0) {
            wf_log_level = (int)i;
            break;
         }
      }
      if (wf_log_level == WF_LOG_INFO && strcmp(level, "info") != 0) {
         /* 打错字也要让人看见：默认档就是 info，这行必定输出。 */
         WF_WSI_ERR("WF_WSI_LOG_LEVEL=\"%s\" not recognized, using info", level);
      }
   }

   /* 老开关 WF_WSI_TRACE=1 等价于抬到 trace，但不能盖过新变量已经给的更高档。 */
   const char *trace = getenv("WF_WSI_TRACE");
   if (trace != NULL && trace[0] != '\0' && trace[0] != '0' &&
       wf_log_level < WF_LOG_TRACE)
      wf_log_level = WF_LOG_TRACE;
}

static const char *
wsi_winfusion_log_level_name(void)
{
   return wf_log_level_names[wf_log_level];
}

VkResult
wsi_wl_init_wsi(struct wsi_device *wsi_device,
                const VkAllocationCallbacks *alloc,
                VkPhysicalDevice physical_device)
{
   wsi_winfusion_read_log_level();

   wsi_device->wsi[VK_ICD_WSI_PLATFORM_WAYLAND] = &wsi_winfusion_interface;
   WF_WSI_LOG("init_wsi: registered wayland interface, family_count=%u, blit_mask=%#lx, "
           "log_level=%s",
           wsi_device->queue_family_count,
           (unsigned long)wsi_device->queue_supports_blit,
           wsi_winfusion_log_level_name());
   return VK_SUCCESS;
}

void
wsi_wl_finish_wsi(struct wsi_device *wsi_device,
                  const VkAllocationCallbacks *alloc)
{
   wsi_device->wsi[VK_ICD_WSI_PLATFORM_WAYLAND] = NULL;
}

void
wsi_wl_surface_destroy(VkIcdSurfaceBase *icd_surface, VkInstance _instance,
                       const VkAllocationCallbacks *pAllocator)
{
   struct wsi_winfusion_surface *surface = (struct wsi_winfusion_surface *)icd_surface;
   VK_FROM_HANDLE(vk_instance, instance, _instance);

   if (surface->surface_sync)
      zwp_linux_surface_synchronization_v1_destroy(surface->surface_sync);
   if (surface->explicit_sync)
      zwp_linux_explicit_synchronization_v1_destroy(surface->explicit_sync);
   if (surface->winfusion_buffer)
      zwp_winfusion_buffer_v1_destroy(surface->winfusion_buffer);
   if (surface->queue)
      wl_event_queue_destroy(surface->queue);

   vk_free2(&instance->alloc, pAllocator, surface);
}

static void
registry_handle_global(void *data, struct wl_registry *registry, uint32_t name,
                       const char *interface, uint32_t version)
{
   struct wsi_winfusion_surface *surface = data;

   if (strcmp(interface, zwp_linux_explicit_synchronization_v1_interface.name) == 0 &&
       surface->explicit_sync == NULL) {
      surface->explicit_sync = wl_registry_bind(
         registry, name, &zwp_linux_explicit_synchronization_v1_interface,
         MIN2(version, 1));
      return;
   }

   if (strcmp(interface, zwp_winfusion_buffer_v1_interface.name) != 0)
      return;
   if (surface->winfusion_buffer != NULL)
      return;

   surface->winfusion_buffer = wl_registry_bind(
      registry, name, &zwp_winfusion_buffer_v1_interface, MIN2(version, 1));
}

static void
registry_handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
}

static const struct wl_registry_listener registry_listener = {
   .global = registry_handle_global,
   .global_remove = registry_handle_global_remove,
};

/* 替代 mesa 的同名函数：只建 surface 结构并绑定私有协议。
 * 用独立的 event queue 做 roundtrip，避免把 wine 自己的事件取走。 */
VKAPI_ATTR VkResult VKAPI_CALL
wsi_CreateWaylandSurfaceKHR(VkInstance _instance,
                            const VkWaylandSurfaceCreateInfoKHR *pCreateInfo,
                            const VkAllocationCallbacks *pAllocator,
                            VkSurfaceKHR *pSurface)
{
   VK_FROM_HANDLE(vk_instance, instance, _instance);
   struct wsi_winfusion_surface *surface;
   struct wl_event_queue *queue;
   struct wl_registry *registry;

   assert(pCreateInfo->sType == VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR);
   assert(pCreateInfo->display != NULL);
   assert(pCreateInfo->surface != NULL);

   surface = vk_zalloc2(&instance->alloc, pAllocator, sizeof(*surface), 8,
                        VK_SYSTEM_ALLOCATION_SCOPE_OBJECT);
   if (surface == NULL)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   surface->base.base.platform = VK_ICD_WSI_PLATFORM_WAYLAND;
   surface->base.display = pCreateInfo->display;
   surface->base.surface = pCreateInfo->surface;

   queue = wl_display_create_queue(pCreateInfo->display);
   if (queue == NULL) {
      vk_free2(&instance->alloc, pAllocator, surface);
      return VK_ERROR_OUT_OF_HOST_MEMORY;
   }
   surface->queue = queue;

   registry = wl_display_get_registry(pCreateInfo->display);
   if (registry != NULL) {
      wl_proxy_set_queue((struct wl_proxy *)registry, queue);
      wl_registry_add_listener(registry, &registry_listener, surface);
      /* 两轮：第一轮拿全局列表，第二轮等 bind 完成。 */
      wl_display_roundtrip_queue(pCreateInfo->display, queue);
      wl_display_roundtrip_queue(pCreateInfo->display, queue);
      wl_registry_destroy(registry);
   }

   if (surface->winfusion_buffer == NULL) {
      wl_event_queue_destroy(queue);
      vk_free2(&instance->alloc, pAllocator, surface);
      WF_WSI_ERR("create_surface: zwp_winfusion_buffer_v1 not advertised by compositor");
      return VK_ERROR_SURFACE_LOST_KHR;
   }

   /* 显式同步是可选能力：合成器没广告就不建，present 退回阻塞兜底。 */
   if (surface->explicit_sync != NULL) {
      surface->surface_sync = zwp_linux_explicit_synchronization_v1_get_synchronization(
         surface->explicit_sync, pCreateInfo->surface);
      if (surface->surface_sync != NULL)
         wl_proxy_set_queue((struct wl_proxy *)surface->surface_sync, queue);
   }

   WF_WSI_LOG("create_surface: ok (display=%p surface=%p explicit_sync=%s)",
           (void *)pCreateInfo->display, (void *)pCreateInfo->surface,
           surface->surface_sync ? "yes" : "no");

   *pSurface = VkIcdSurfaceBase_to_handle(&surface->base.base);
   return VK_SUCCESS;
}
