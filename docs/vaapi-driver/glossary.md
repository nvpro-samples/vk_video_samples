# VA-API glossary

The [user guide](../../vk_video_vaapi/README.md) and the [architecture guide](vaapi-driver-architecture.md)
use these definitions as link titles. Follow a term to read its definition here.

### 4:2:0

Four brightness samples share one pair of color samples in each two-by-two block of pixels.

### 4:2:2

Two neighboring brightness samples in a row share one pair of color samples.

### 4:4:4

Every brightness sample has its own pair of color samples.

### Bitstream

The compressed bytes for a video sequence. Decoding consumes them and encoding produces them.

### BT.601

An ITU video standard associated with standard definition. Its matrix for converting between RGB and luma and chroma differs from BT.709.

### BT.709

An ITU video standard for high definition. Its matrix gives a different weight to each RGB channel than BT.601.

### CBR

Constant bit rate. The encoder aims to spend bits at a steady rate over time.

### Coded buffer

The VA buffer that receives compressed output. Map it to read the encoded bytes.

### Configuration attribute

A VA type and value pair. A driver can report a set of capabilities on query and accept a specific choice when the client creates a configuration.

### Context

The VA object that keeps the state of one decode, encode or processing pipeline across pictures.

### CQP

Constant quantization parameter. The client chooses quantization settings and the resulting bit rate varies.

### dma-buf

A Linux buffer shared by file descriptor. Different drivers can access the same memory if they agree on layout and synchronization.

### DPB

Decoded picture buffer. The codec keeps reconstructed pictures here so later pictures can refer to them.

### DPB slot

A numbered place in a video session for a reference picture. A slot can be reassigned independently of the picture’s VA handle.

### DRM

Direct Rendering Manager. The Linux graphics subsystem that exposes GPU device nodes and buffer sharing.

### DRM format modifier

A number describing how pixels are laid out in memory, such as a particular tiling or compression scheme.

### Entry point

The operation a VA configuration performs with its profile: decoding, encoding or video processing.

### Fence

A signal that GPU work has finished. An external reader must wait for the signal before using the result.

### FourCC

A four-character code that identifies a pixel format, such as NV12. The modifier describes its memory layout.

### Futex

A Linux mechanism that lets threads wait or wake through the kernel when a user-space lock needs help. The priority inheritance operations handle locks with priority-aware scheduling.

### GBM

Generic Buffer Management. A Linux interface used to allocate or import images for display and rendering.

### GOB

Group of bytes. The unit NVIDIA's block-linear layout arranges pixels in. A block is a power-of-two number of GOBs high.

### HEVC

High Efficiency Video Coding, also called H.265.

### HRD

Hypothetical reference decoder. Its buffer model describes how quickly coded data arrives and is consumed.

### I420

An 8-bit 4:2:0 format with three planes, one each for Y, U and V. NV12 interleaves the two chroma planes.

### IDR

Instantaneous decoding refresh. This picture starts a new reference history for H.264 or H.265.

### Image layout

The state of a Vulkan image that says which kind of access it is ready for, such as decode output or encode input. A transition changes it and must be ordered with other accesses. A transition from the undefined layout may discard the contents.

### libva

The Linux library that exposes VA-API to applications and loads the selected driver.

### MMCO

Memory management control operation. An H.264 command that updates which pictures the decoder keeps as references.

### NV12

An 8-bit 4:2:0 format with a plane of brightness samples followed by a plane of interleaved U and V samples.

### P010

A 10-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper ten bits of a 16-bit word.

### P012

A 12-bit 4:2:0 format with the same plane order as NV12. Each sample occupies the upper twelve bits of a 16-bit word.

### Packed headers

Codec headers supplied by the VA client as bitstream bytes alongside the structured encode parameters.

### Packet

The description of one picture for the codec library. It carries codec parameters, references and information about the bitstream.

### POC

Picture order count. A value that determines display order, which can differ from decoding order.

### PPS

Picture parameter set. H.264 and H.265 settings shared by the slices of a picture.

### Priority inheritance

When a higher-priority thread waits for a mutex, the system can temporarily raise the priority of the thread holding it so it can finish and release the lock.

### Private surface

A GPU image the driver allocates for VA operations without an external memory handle. VA clients can use it on the device or copy pixels to and from host memory. It cannot be exported as a dma-buf.

### Profile

A named set of coding tools and limits within a codec, such as HEVC Main 10.

### PSNR

Peak signal-to-noise ratio. A measure of pixel similarity in decibels. Higher values mean less squared error against the chosen reference.

### QP

Quantization parameter. Higher values generally reduce both the number of bits and the amount of detail retained.

### Queue family

A group of Vulkan queues with the same capabilities, such as decoding video or copying images.

### Reference picture

A reconstructed picture the codec keeps to predict parts of later pictures.

### Render node

A Linux device file such as /dev/dri/renderD128 that lets an application submit work to a GPU.

### RGB

A representation of color using red, green and blue components. RGBA adds alpha and RGBX reserves the last component.

### ROI

Region of interest. The client can request different quantization in a selected rectangle of the picture.

### Rolling intra refresh

The encoder codes a different region of each picture without reference to earlier pictures. After one cycle the whole frame is refreshed, and a decoder recovers without a key frame.

### RT format

Render target format. A VA category describing sampling and bit depth, distinct from the precise pixel layout.

### Seccomp

A Linux facility for filtering system calls. Chromium uses it to restrict the operations available to a sandboxed process.

### Session

A Vulkan object holding the codec state and limits for a sequence, including its maximum dimensions and reference slots.

### Shared surface

A surface imported from or exported to a dma-buf. External access requires agreement about when each reader and writer finishes.

### SPS

Sequence parameter set. H.264 and H.265 settings that apply across pictures, such as dimensions and coding tools.

### Std

The Vulkan Video standard codec structures used to pass codec-specific parameters to the driver.

### Surface

A VA handle for one uncompressed picture. The underlying pixels may be in driver memory or in an imported buffer.

### Timeline semaphore

A Vulkan synchronization object with an increasing counter. A queue can wait for a specific value without blocking the CPU.

### UUID

Universally unique identifier. Here it selects a physical Vulkan device independently of its Linux device number.

### VA display

The libva connection through which a client creates configurations, contexts, surfaces and buffers. It can operate without a window.

### VA-API

Video Acceleration API. Applications use it to request hardware video decoding, encoding and processing.

### VBR

Variable bit rate. The encoder can spend more bits on complex pictures while targeting an average rate.

### VPP

Video post-processing. This driver uses a compute shader to crop, scale or convert a picture.

### Vulkan Video

The Vulkan extensions for submitting video decode and encode work to GPU queues.

### YUV

Here this means digital Y′CbCr video, with one luma component and two color-difference components.
