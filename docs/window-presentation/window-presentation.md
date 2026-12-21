# Window presentation in the Vulkan Video Samples

The decoder demos show decoded pictures in a window. The encoder demo can show its input
pictures in a window while it encodes. Both use one presenter, `vkvideo-present`, built on
[GLFW](https://www.glfw.org/) 3.4. GLFW opens the window and creates the Vulkan surface on
Windows (Win32) and on Linux (X11 or Wayland). The presenter owns the swapchain and the present
loop.

This page describes the components, the start-up order, the present loop, the build options,
the command-line options that concern the window, headless runs and troubleshooting. For the
general build steps see [BUILD.md](../../BUILD.md); for an overview of the samples see
[README.md](../../README.md).

## Contents

- [Components](#components)
- [The presenter interface](#the-presenter-interface)
- [Start-up order](#start-up-order)
- [The present loop](#the-present-loop)
- [Decode display and the encoder's input window](#decode-display-and-the-encoders-input-window)
- [Building with GLFW](#building-with-glfw)
- [Command-line options](#command-line-options)
- [Running headless](#running-headless)
- [Troubleshooting](#troubleshooting)
- [Source files](#source-files)

## Components

![Applications, the presenter, GLFW and the window systems](figures/platforms.svg)

| Component | Files | Responsibility |
|---|---|---|
| Applications | `vk_video_decoder/demos/vk-video-dec/Main.cpp` (`vk-video-dec-test`), `vk_video_decoder/test/vulkan-video-dec/Main.cpp` (`vulkan-video-dec-test`), `vk_video_encoder/demos/vk-video-enc/Main.cpp` (`vk-video-enc-test`) | Decide whether to present. Add GLFW's instance extensions, create the presenter, select the device, run the loop. |
| `vkvideo-present` | `common/libs/VkPresent/` | Static library. `GlfwPresenter` owns the window, the surface, the swapchain and the present loop. |
| `Shell` | `common/libs/VkPresent/Shell.h`, `Shell.cpp` | Window-system-independent part of the presenter: back buffers, swapchain creation and resize, acquire and present. |
| `PresentSupport` | `common/libs/VkCodecUtils/PresentSupport.h` | One query: can this queue family present to the application's window? |
| `VulkanDeviceContext` | `common/libs/VkCodecUtils/VulkanDeviceContext.h`, `.cpp` | Instance, device selection, queues. Picks a present queue family through `PresentSupport`. |
| Frame processors | `common/libs/VkCodecUtils/VulkanFrame.cpp`, `VulkanDecoderFrameProcessor.h`, `VulkanEncoderFrameProcessor.h` | Take the next picture from a video queue and draw it into the swapchain image. |
| Display queue | `common/libs/VkCodecUtils/VulkanVideoDisplayQueue.h` | Hands the encoder's input pictures to the window without blocking either side. |
| GLFW 3.4 | `cmake/Glfw.cmake` | Window, events and `VkSurfaceKHR` for Win32, X11 and Wayland. |

Rules that hold across the tree:

- Only the applications that present link `vkvideo-present` and GLFW. No library of the samples
  links either (`common/libs/VkPresent/CMakeLists.txt`, `cmake/Glfw.cmake`).
- The libraries never include a window-system header. They see presentation only through
  `PresentSupport` (`common/libs/VkCodecUtils/PresentSupport.h`).
- There is no direct-to-display path. `InitVulkanDecoderDevice()` returns
  `VK_ERROR_FEATURE_NOT_PRESENT` when asked for one
  (`common/libs/VkCodecUtils/VulkanDeviceContext.cpp`).

## The presenter interface

`PresentSupport` is the only presentation type the libraries know:

```cpp
class PresentSupport {
public:
    virtual bool CanPresent(VkPhysicalDevice physicalDevice, uint32_t queueFamily) const = 0;
};
```

`VulkanDeviceContext::InitPhysicalDevice()` takes a `const PresentSupport*`. With a non-null
pointer, a physical device is selected only if one of its queue families can present. With
`nullptr`, no present queue is looked for. The decoder library's entry point,
`CreateVulkanVideoDecoder()` (`vk_video_decoder/include/vulkan_video_decoder.h`), takes the same
pointer. A caller that lets the decoder library create the device for a display adds its window
system's surface instance extensions to the device context first, with
`AddReqInstanceExtension()`.

`Shell` (`common/libs/VkPresent/Shell.h`) implements `PresentSupport` and adds the present loop.
Its `Configuration` holds:

| Field | Default | Meaning |
|---|---|---|
| `m_windowName` | (required) | Window title. The demos pass the program name. |
| `m_backBufferCount` | 4 | Requested swapchain image count, clamped to the surface's limits. |
| `m_initialWidth`, `m_initialHeight` | 1920, 1080 | Size of the window when it opens. |
| `m_vsync` | `true` | Present-mode preference, see [The present loop](#the-present-loop). |

`GlfwPresenter` (`common/libs/VkPresent/GlfwPresenter.h`) is the GLFW implementation:

| Member | What it does |
|---|---|
| `static GetRequiredInstanceExtensions(extensions)` | Initializes GLFW once for the process and returns `glfwGetRequiredInstanceExtensions()`. Fails when no window system can be opened, when GLFW finds no Vulkan loader, or when the window system offers no surface extension. |
| `static Create(vkDevCtx, configuration, shell)` | Creates the presenter. `GetRequiredInstanceExtensions()` must have succeeded first. |
| `CanPresent(physicalDevice, queueFamily)` | `glfwGetPhysicalDevicePresentationSupport()`. Works before any window exists. |
| `AttachFrameProcessor(frameProcessor)` | Inherited from `Shell`. Sets the object that draws each frame and receives keys. |
| `RunLoop()` | Opens the window, creates the surface and the swapchain, presents until the frame processor or the user ends the loop, then destroys them and closes the window. Runs on the thread that initialized GLFW. |
| `QuitLoop()` | Ends the loop. Callable from any thread: it sets a flag and wakes the loop with `glfwPostEmptyEvent()`. |

GLFW stays initialized until the process exits. The device context keeps pointers to the
extension names GLFW returns, and those names live until `glfwTerminate()`.

## Start-up order

![Start-up order with a window](figures/init-order.svg)

The instance must enable the surface extensions before a surface can be created, so GLFW is
initialized first. `CanPresent()` needs no window, so the device, with its present queue, is
chosen before the window opens.

1. **GLFW and instance extensions.** The application calls
   `GlfwPresenter::GetRequiredInstanceExtensions()`. This calls `glfwInit()` (with the platform
   hint from `VVS_PRESENT_PLATFORM`, if set) and returns the surface extensions of the window
   system in use: `VK_KHR_surface` plus `VK_KHR_win32_surface`, an X11 surface extension or
   `VK_KHR_wayland_surface`. The application adds each with
   `VulkanDeviceContext::AddReqInstanceExtension()`.
2. **Generic WSI extensions.** `VK_KHR_surface` on the instance and `VK_KHR_swapchain` on the
   device. The decoder demos get them from `InitVulkanDecoderDevice(..., enableWsi = true, ...)`
   (`VulkanDeviceContext.cpp`). The encoder demo adds them itself (`vk-video-enc/Main.cpp`).
3. **Instance.** `InitVulkanDecoderDevice()` or `InitVulkanDevice()` creates the `VkInstance`.
4. **Presenter.** `GlfwPresenter::Create()`. No window exists yet.
5. **Device selection.** `InitPhysicalDevice(..., presenter, ...)` walks the physical devices
   and their queue families. It records the first family for which `CanPresent()` is true as the
   present family, and selects a device only if the requested queue types and a present family
   are all found. The decoder demos request graphics, transfer and decode (and compute when a
   filter or a linear output file needs it). The encoder demo requests graphics and encode (and
   compute when its filter is on).
6. **Device.** `CreateVulkanDevice(..., createGraphicsQueue = true, createPresentQueue = true, ...)`.
7. **Video objects.** The decoder or encoder is created on this device.
8. **Loop.** `AttachFrameProcessor()`, then `RunLoop()`. Inside it the window opens, then
   `glfwCreateWindowSurface()` creates the surface, then the swapchain is created for the
   window's framebuffer size.

With `--noPresent` (decoder) or without `--enableDebugEncoderInputDisplay` (encoder) steps 1, 2,
4 and 8 do not run, GLFW is never initialized, and step 5 passes `nullptr` instead of the
presenter.

## The present loop

![The present loop](figures/present-loop.svg)

`GlfwPresenter::RunLoop()` (`common/libs/VkPresent/GlfwPresenter.cpp`) does this:

1. Open a resizable window with no client API (`GLFW_CLIENT_API = GLFW_NO_API`), at the
   configured size, titled with the configured name.
2. `Shell::CreateContext()`: create the back buffers (one more than the configured count) with
   their semaphores and fences, create the surface, check that the present family supports it,
   take the first surface format the device reports, and attach the frame processor.
3. Create the swapchain for the framebuffer size (`Shell::ResizeSwapchain()`).
4. Loop until `QuitLoop()` is called:
   - `glfwPollEvents()` runs the key, close and framebuffer-size callbacks.
   - While the window is minimized, wait for events (`glfwWaitEvents()`) and present nothing.
   - If the swapchain is out of date, read the framebuffer size. At 0 x 0 wait for events;
     otherwise rebuild the swapchain.
   - `Shell::AcquireBackBuffer()`: `vkAcquireNextImageKHR`. On `VK_ERROR_OUT_OF_DATE_KHR` mark
     the swapchain out of date and go round again. On `VK_SUBOPTIMAL_KHR` use the image and mark
     the swapchain for a rebuild.
   - `Shell::PresentBackBuffer()`: call the frame processor's `OnFrame()` with the acquire
     semaphore to wait on and a render semaphore to signal, then `vkQueuePresentKHR` on the
     present queue, under the device context's queue lock. If `OnFrame()` returns `false` (end
     of stream), the loop ends after this present.
5. `Shell::DestroyContext()`: wait for the device to be idle, destroy the swapchain and the
   surface, detach the frame processor, free the back buffers. Then destroy the window.

**Swapchain.** `Shell::ResizeSwapchain()` (`common/libs/VkPresent/Shell.cpp`) takes the
surface's `currentExtent`. When the surface leaves the extent to the application, as Wayland
does, it uses the framebuffer size from GLFW. The extent is clamped to the surface limits. The
image count is the configured back-buffer count, clamped to `minImageCount` and
`maxImageCount`. Images are `COLOR_ATTACHMENT`. If the graphics and present families differ,
the images are shared `CONCURRENT` between them. A rebuild passes the old swapchain as
`oldSwapchain`, waits for the device to be idle and destroys the old one. Each new swapchain is
logged: `Presenting at <w>x<h>, format <f>, present mode <m>, <n> images`.

**Present mode and frame pacing.** With `m_vsync` set (the default),
`VK_PRESENT_MODE_MAILBOX_KHR` is used when the surface offers it, otherwise
`VK_PRESENT_MODE_FIFO_KHR`. With `m_vsync` clear, `VK_PRESENT_MODE_IMMEDIATE_KHR` is used when
offered, otherwise FIFO. There is no pacing to the stream's timestamps: the window shows
pictures as fast as the present mode allows (see also the feature list in
[README.md](../../README.md)).

**Resize and minimize.** The framebuffer-size callback rebuilds the swapchain for any non-zero
size. A zero size (minimized) is ignored; the loop then waits for events until the window has an
extent again.

**Keys and close.** GLFW key presses and repeats are mapped to `FrameProcessor::Key` and passed
to the frame processor's `OnKey()`:

| Key | Effect in the samples |
|---|---|
| Esc | Ends the loop and closes the window. |
| Window close button | `KEY_SHUTDOWN`: ends the loop and closes the window. |
| Arrow keys, Page Up, Page Down, Space | Passed to the frame processor. They do not change playback. |

The close callback keeps the window open if the frame processor returns `true` for
`KEY_SHUTDOWN`; the samples' frame processor (`VulkanFrame::OnKey()`) returns `false`.

## Decode display and the encoder's input window

![How the decoder and the encoder use the window](figures/decode-encode.svg)

### Decoder demos

`vk-video-dec-test` and `vulkan-video-dec-test` present by default.

- The main thread runs the GLFW loop. Each `OnFrame()` of the decoder frame processor
  (`VulkanFrame<VulkanDecodedFrame>`, `common/libs/VkCodecUtils/VulkanFrame.cpp`) releases the
  previous picture and calls the video queue's `GetNextFrame()`. That call parses and decodes
  until a picture is ready (`VulkanVideoProcessor::GetNextFrame()`). The window therefore drives
  the decode: one picture per present.
- The frame processor draws the decoded YCbCr picture into the swapchain image with the graphics
  queue, sampling it through a `VkSamplerYcbcrConversion`. It waits on the acquire semaphore and
  signals the render semaphore that the present waits on.
- `--displayBackBufferSize` sets the swapchain image count.
- The window opens at 1920 x 1080 and can be resized. The picture is scaled to the window.
- At the end of the stream, or after `--maxFrameCount` pictures, `OnFrame()` returns `false` and
  the loop ends. Esc or closing the window ends it early.
- `-o` writes the pictures to a file while they are shown.

### Encoder input window

`vk-video-enc-test --enableDebugEncoderInputDisplay` shows the pictures the encoder reads. The
option is for testing; it slows the encode on purpose.

- The demo, not the encoder library, owns the window and the display queue
  (`vk_video_encoder/demos/vk-video-enc/Main.cpp`). The window opens at the encode width and
  height, with 4 swapchain images.
- The encode runs on a second thread, so that GLFW's window and events stay on the main thread.
  The encode loop sleeps 200 ms before each input picture, so the pictures can be examined.
- For each input picture the encoder signals a value on a timeline semaphore of its own (the
  display timeline) when the picture is staged, then adds the picture to the display queue
  (`VkVideoEncoder::DisplayQueue`, `vk_video_encoder/libs/VkVideoEncoder/VkVideoEncoder.h`). The
  window waits on that value before it draws the picture. The encode never waits on the window.
- The display queue (`VulkanVideoDisplayQueue`) holds at most 4 pending pictures:
  - A producer waits at most 100 ms for room, then drops the oldest pending picture.
  - The window waits at most 50 ms for a picture, then shows the last one again, so it keeps
    handling events while the encoder is slow.
  - States: open; draining (the encoder is done, the window shows what is left); closed (the
    window is gone, every later picture is dropped).
- When the encode ends, the encode thread stops the queue and ends the loop.
- When the window is closed (or Esc is pressed) first, the queue is closed and the encode
  continues to the end. With `--stopEncodeOnDisplayClose` the encode stops instead: the pictures
  already given to the encoder are finished, and the program exits with code 130.
- At exit the demo logs how many input pictures were not shown.

The CTest `DisplayQueueCloseStress` (`common/libs/tests/display_queue/`, label `device-free`)
closes the display queue at random points under load.

## Building with GLFW

![How CMake finds GLFW](figures/cmake.svg)

`vkvideo-present` is built when `BUILD_DEMOS` or `BUILD_TESTS` is on (both are on by default) and
`DEQP_TARGET` is not defined (root `CMakeLists.txt`). Its `CMakeLists.txt` includes
`cmake/Glfw.cmake`, which provides the `glfw` target.

### `VVS_GLFW_SOURCE`

| Value | Behaviour |
|---|---|
| `AUTO` (default) | Use an installed GLFW 3.4 or newer if `find_package(glfw3 3.4 CONFIG)` finds one; otherwise fetch and build GLFW release 3.4. |
| `SYSTEM` | Use an installed GLFW 3.4 or newer. Configuration fails if none is found. |
| `FETCH` | Always fetch and build GLFW release 3.4 (`https://github.com/glfw/glfw.git`, tag `3.4`). |

Details:

- If a `glfw` target already exists, for example in a parent project, it is used and nothing is
  searched or fetched.
- GLFW 3.4 is the minimum because it is the first release that chooses the window system at run
  time. An installed GLFW older than 3.4 is ignored by `AUTO` and rejected by `SYSTEM`.
- An installed GLFW is found through its CMake package files (`glfw3Config.cmake`). Point
  `CMAKE_PREFIX_PATH` or `glfw3_DIR` at a GLFW installed outside the default search paths.
- A fetched GLFW is configured with its docs, tests, examples and install rules off. On Linux it
  builds both the X11 and the Wayland back end (`GLFW_BUILD_X11`, `GLFW_BUILD_WAYLAND`, both
  `ON`). These are ordinary cache options; set one to `OFF` to drop that back end and its build
  dependencies.
- Fetching needs Git and network access at configure time. For an offline build, pass a local
  GLFW 3.4 source tree with CMake's `-DFETCHCONTENT_SOURCE_DIR_GLFW=<path>`, or use
  `VVS_GLFW_SOURCE=SYSTEM`.
- The configure output reports the choice: `GLFW: using the system package <version>` or
  `GLFW: fetching release 3.4`.

### Linux

The packages in [BUILD.md](../../BUILD.md) cover the samples. A fetched GLFW with both back ends
also needs the X11 and Wayland development packages. The CI workflows
(`.github/workflows/main.yml`, `.github/workflows/test.yml`) install these on Ubuntu:

```bash
sudo apt install libx11-dev libxrandr-dev libxinerama-dev libxcursor-dev libxi-dev \
    libwayland-dev libxkbcommon-dev libvulkan-dev
```

With `VVS_GLFW_SOURCE=SYSTEM`, install your distribution's GLFW development package instead,
provided it is version 3.4 or newer.

### Windows

The Windows build follows [BUILD.md](../../BUILD.md): Visual Studio, CMake, Python, Git and the
Vulkan SDK. Nothing in the window code needs more:

- With the default `AUTO` and no installed GLFW package, CMake fetches GLFW 3.4 with Git and
  builds it with the project, using the Win32 back end.
- To use a GLFW you built or installed, configure with `-DVVS_GLFW_SOURCE=SYSTEM` and
  `-DCMAKE_PREFIX_PATH=<GLFW install prefix>`.
- GLFW loads the Vulkan loader (`vulkan-1.dll`) at run time. The surface extension is
  `VK_KHR_win32_surface`.
- The Windows CI job (`vk_video_samples-win` in `.github/workflows/main.yml`) configures with the
  default options, so it takes the `AUTO` path.

This section describes what the build files and the code do on Windows.

## Command-line options

Only these options concern the window.

### `vk-video-dec-test` and `vulkan-video-dec-test`

Options are parsed in `common/libs/VkCodecUtils/DecoderConfig.h`.

| Option | Effect on the window |
|---|---|
| `--noPresent` | No window: decode headless. GLFW is not initialized. |
| `--headless` | Same as `--noPresent`. |
| `--displayBackBufferSize <n>` | Swapchain image count (default 3), clamped to the surface's limits. |
| `-c`, `--maxFrameCount <n>` | The loop ends after `n` pictures. |
| `--loop <n>` | Plays the input `n` times in the same window. |
| `--deviceID <hex>`, `--deviceUuid <uuid>` | Choose the GPU. With a window, the GPU must also have a queue family that can present. |
| `--queueSize <n>` | Decode operations in flight. Used only with `--noPresent`. |

Not window options, although the names suggest it:

- `-w`, `--initialWidth` and `-h`, `--initialHeight` are hints about the video, not the window
  size. The decoder window always opens at 1920 x 1080.
- `--disableVsync` (`-b`) is parsed, but the demos do not pass it to the presenter; the present
  mode is chosen with `m_vsync` set.

There is no fullscreen option and no window-size option.

### `vk-video-enc-test`

Options are parsed in `vk_video_encoder/libs/VkVideoEncoder/VkEncoderConfig.cpp`.

| Option | Effect |
|---|---|
| `--enableDebugEncoderInputDisplay` | Opens a window that shows the encoder's input pictures. Testing only. Without it the encoder opens no window. |
| `--stopEncodeOnDisplayClose` | With the input window: closing it or pressing Esc stops the encode. The pictures already given to the encoder are finished and the program exits with code 130. Without it the encode continues to the end. |
| `--deviceID <hex>`, `--deviceUuid <uuid>` | Choose the GPU. With the input window, the GPU must also have a queue family that can present. |

### Environment

| Variable | Effect |
|---|---|
| `VVS_PRESENT_PLATFORM` | `x11`, `wayland` or `win32`: ask GLFW for that window system (`glfwInitHint(GLFW_PLATFORM, ...)`). Other values are ignored. Unset: GLFW chooses. |

## Running headless

A run without a window needs no display server, no GLFW initialization, no surface extensions
and no graphics or present queue.

```bash
# Decode to a file without a window
./vk_video_decoder/demos/vk-video-dec-test -i input.mp4 --noPresent -o out.y4m

# Encode: the encoder opens no window unless asked
./vk_video_encoder/demos/vk-video-enc-test -i input.yuv -o out.264 \
    --inputWidth 1920 --inputHeight 1080 --codec h264 --numFrames 10
```

Without `--noPresent` and with no window system, the decoder demos stop at start-up with
`Cannot present: no window system. Use --noPresent to decode without one.` The encoder demo with
`--enableDebugEncoderInputDisplay` stops with `Cannot present: no window system is available.`

The test runners in `tests/` and `scripts/` pass `--noPresent` to the decoder.
`tests/vvs_test_runner.py --decode-display` leaves it out, so the decode tests open a window. See
[tests/README.md](../../tests/README.md) and [VIDEO_TEST_SUITE.md](../VIDEO_TEST_SUITE.md).

## Troubleshooting

| Symptom | Cause and fix |
|---|---|
| `Cannot present: no window system...` | `glfwInit()` failed: no `DISPLAY` or `WAYLAND_DISPLAY` on Linux, or the requested `VVS_PRESENT_PLATFORM` back end is not built into GLFW. Start from a desktop session, set the right variable, or run with `--noPresent`. A `GLFW error 0x...` line before it gives GLFW's reason. |
| `GLFW found no Vulkan loader.` | GLFW could not load the Vulkan loader library. Install the Vulkan loader (and on Windows the GPU driver, which provides `vulkan-1.dll`). |
| `The window system offers no Vulkan surface extension.` | The loader or driver does not expose the surface extension for this window system. On Linux try the other window system with `VVS_PRESENT_PLATFORM`. |
| `Can't initialize the Vulkan physical device!` with a window, but the same run works with `--noPresent` | No GPU has a queue family that can present to this window together with the requested graphics and video queues. This happens when the display is driven by a different GPU than the one that decodes or encodes. Choose the GPU with `--deviceID` or `--deviceUuid`, run the session on that GPU, or run headless. |
| `Could not open a window to present to.` | `glfwCreateWindow()` failed after GLFW initialized. See the `GLFW error` line. |
| Wrong window system on Linux | GLFW uses Wayland when the session offers it and X11 otherwise. Set `VVS_PRESENT_PLATFORM=x11` to use X11 (XWayland in a Wayland session), or `wayland` to require Wayland. An installed GLFW built without a back end cannot use it; use `VVS_GLFW_SOURCE=FETCH` to build both. |
| Remote sessions | Presenting needs a window system that the GPU's Vulkan driver can present to. A forwarded X11 connection (`ssh -X`) or a remote desktop session may offer none. Run with `--noPresent` and write the output with `-o`. |
| Playback faster than the stream's frame rate | Expected: there is no pacing to timestamps, see [The present loop](#the-present-loop). |
| Window shows nothing while minimized | Expected: the loop waits for events while the window has no extent. The decoder also stops decoding, since the window drives it. |
| Resize is slow | Each swapchain rebuild waits for the device to be idle. |

The log line `Presenting at <w>x<h>, format <f>, present mode <m>, <n> images` shows each
swapchain the presenter creates. Run with validation layers as described in
[README.md](../../README.md) to check the WSI calls.

## Source files

| Path | Contents |
|---|---|
| `common/libs/VkPresent/GlfwPresenter.h`, `GlfwPresenter.cpp` | GLFW presenter: initialization, extensions, window, callbacks, loop |
| `common/libs/VkPresent/Shell.h`, `Shell.cpp` | Back buffers, swapchain, acquire, present |
| `common/libs/VkPresent/CMakeLists.txt` | `vkvideo-present` static library |
| `common/libs/VkCodecUtils/PresentSupport.h` | `CanPresent()` query for the libraries |
| `common/libs/VkCodecUtils/VulkanDeviceContext.cpp` | Present family selection, WSI extensions in `InitVulkanDecoderDevice()` |
| `common/libs/VkCodecUtils/VulkanFrame.cpp` | Frame processor: `OnFrame()`, `OnKey()`, drawing |
| `common/libs/VkCodecUtils/VulkanVideoDisplayQueue.h` | Display queue between a producer and the window |
| `cmake/Glfw.cmake` | `VVS_GLFW_SOURCE`, find or fetch GLFW |
| `vk_video_decoder/demos/vk-video-dec/Main.cpp` | Decoder demo start-up |
| `vk_video_decoder/test/vulkan-video-dec/Main.cpp` | Decoder library test start-up |
| `vk_video_decoder/include/vulkan_video_decoder.h` | `CreateVulkanVideoDecoder()` and its `PresentSupport` argument |
| `vk_video_encoder/demos/vk-video-enc/Main.cpp` | Encoder demo start-up, encode thread, window |
| `vk_video_encoder/libs/VkVideoEncoder/VkVideoEncoder.h`, `.cpp` | `DisplayQueue`: display timeline and enqueue |
| `common/libs/tests/display_queue/` | `DisplayQueueCloseStress` CTest |
