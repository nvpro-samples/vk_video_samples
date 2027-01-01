/*
 * Copyright 2026 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *    http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * vkva-egl-export <render node | auto>: the planes of an exported surface through the EGL of the same GPU, as a client
 * shows them. An NV12, a P010 and a P012 surface are filled with vaPutImage and exported with a layer for each plane: on
 * the thread of the EGL display, as mpv does, and on a thread without a display, as Firefox does. EGL must import each
 * plane under the DRM format the export names it with, and a shader must read every sample that was put in, Cb in the
 * first component of a chroma texel and Cr in the second. EGL implementations list different names for such a texel (GR88
 * and GR1616, or RG88 and RG1616), and a client whose EGL does not know the name decodes in software.
 * The export of both planes in one layer must be imported where EGL lists its format and modifier.
 *
 * Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set; "auto" takes the first render node where the driver
 * starts. Exit 0 passes, 1 fails, 77 skips: no such node, no surface that can be exported, or no EGL device for the node.
 */

#if VA_API_SUPPORT

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

#ifndef EGL_DRM_RENDER_NODE_FILE_EXT
#define EGL_DRM_RENDER_NODE_FILE_EXT 0x3377
#endif

// ---- OpenGL ES 3.0, loaded through eglGetProcAddress (no GLES headers needed) ----

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
typedef int GLsizei;
typedef char GLchar;
constexpr GLenum GL_TRIANGLES = 0x0004;
constexpr GLenum GL_UNSIGNED_INT = 0x1405;
constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
constexpr GLenum GL_TEXTURE_MAG_FILTER = 0x2800;
constexpr GLenum GL_TEXTURE_MIN_FILTER = 0x2801;
constexpr GLint GL_NEAREST = 0x2600;
constexpr GLenum GL_RGBA16UI = 0x8D76;
constexpr GLenum GL_RGBA_INTEGER = 0x8D99;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40;
constexpr GLenum GL_COLOR_ATTACHMENT0 = 0x8CE0;
constexpr GLenum GL_FRAMEBUFFER_COMPLETE = 0x8CD5;
constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
constexpr GLenum GL_LINK_STATUS = 0x8B82;

struct Gl {
    GLuint (*CreateShader)(GLenum);
    void (*ShaderSource)(GLuint, GLsizei, const GLchar* const*, const GLint*);
    void (*CompileShader)(GLuint);
    GLuint (*CreateProgram)();
    void (*AttachShader)(GLuint, GLuint);
    void (*LinkProgram)(GLuint);
    void (*GetProgramiv)(GLuint, GLenum, GLint*);
    void (*UseProgram)(GLuint);
    void (*GenTextures)(GLsizei, GLuint*);
    void (*DeleteTextures)(GLsizei, const GLuint*);
    void (*BindTexture)(GLenum, GLuint);
    void (*TexParameteri)(GLenum, GLenum, GLint);
    void (*TexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
    void (*GenFramebuffers)(GLsizei, GLuint*);
    void (*DeleteFramebuffers)(GLsizei, const GLuint*);
    void (*BindFramebuffer)(GLenum, GLuint);
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
    GLenum (*CheckFramebufferStatus)(GLenum);
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
    void (*DrawArrays)(GLenum, GLint, GLsizei);
    void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
    GLenum (*GetError)();
    void (*EGLImageTargetTexture2DOES)(GLenum, void*);
};

constexpr int kWidth = 642;
constexpr int kHeight = 362;

int g_failures = 0;

void Fail(const std::string& what) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    g_failures++;
}

std::string Name(uint32_t fourcc) {
    std::string name;
    for (int i = 0; i < 4; i++) {
        const char c = static_cast<char>((fourcc >> (8 * i)) & 0xff);
        name += (c == ' ') ? "" : std::string(1, c);
    }
    return name;
}

template <typename T>
bool Load(T* function, const char* name) {
    *function = reinterpret_cast<T>(eglGetProcAddress(name));
    return *function != nullptr;
}

// The code of a sample: component is 0, or 0 for Cb and 1 for Cr. The components of a chroma texel have no value in common
// at most places, so an exchange of the two shows.
uint32_t Sample(int plane, int component, int x, int y, int bits) {
    const int value = (plane == 0) ? 3 * x + 5 * y : (component == 0) ? 7 * x + 16 : 11 * y + 64;
    return static_cast<uint32_t>((bits == 8) ? value : 13 * value) & ((1u << bits) - 1);
}

// An EGL context on the GPU of a render node, without a window system, and a program that reads a texture's texels as
// 16-bit codes.
class EglReader {
   public:
    // False when EGL has no device for the node or the device misses what the test needs; the reason is in why.
    bool Open(const std::string& node, std::string* why);
    ~EglReader();

    // Whether EGL lists the modifier for the format.
    bool Lists(uint32_t format, uint64_t modifier) const;

    struct Plane {
        int fd;
        uint32_t offset;
        uint32_t pitch;
    };
    EGLImageKHR Import(uint32_t format, int width, int height, uint64_t modifier, const std::vector<Plane>& planes) const;
    void Destroy(EGLImageKHR image) const { m_destroyImage(m_display, image); }
    // The texels of a single-plane image, four codes of 16 bits each; empty when GL reports an error.
    std::vector<uint32_t> Read(EGLImageKHR image, int width, int height) const;

   private:
    bool Program();

    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLContext m_context = EGL_NO_CONTEXT;
    PFNEGLCREATEIMAGEKHRPROC m_createImage = nullptr;
    PFNEGLDESTROYIMAGEKHRPROC m_destroyImage = nullptr;
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC m_queryModifiers = nullptr;
    Gl m_gl = {};
    GLuint m_program = 0;
};

bool EglReader::Open(const std::string& node, std::string* why) {
    PFNEGLQUERYDEVICESEXTPROC queryDevices;
    PFNEGLQUERYDEVICESTRINGEXTPROC deviceString;
    PFNEGLGETPLATFORMDISPLAYEXTPROC platformDisplay;
    if (!Load(&queryDevices, "eglQueryDevicesEXT") || !Load(&deviceString, "eglQueryDeviceStringEXT") ||
        !Load(&platformDisplay, "eglGetPlatformDisplayEXT")) {
        *why = "EGL cannot list its devices";
        return false;
    }
    EGLDeviceEXT devices[32];
    EGLint count = 0;
    queryDevices(32, devices, &count);
    for (EGLint i = 0; (i < count) && (m_display == EGL_NO_DISPLAY); i++) {
        const char* extensions = deviceString(devices[i], EGL_EXTENSIONS);
        if ((extensions == nullptr) || (strstr(extensions, "EGL_EXT_device_drm_render_node") == nullptr)) {
            continue;
        }
        const char* file = deviceString(devices[i], EGL_DRM_RENDER_NODE_FILE_EXT);
        if ((file == nullptr) || (node != file)) {
            continue;
        }
        const EGLDisplay display = platformDisplay(EGL_PLATFORM_DEVICE_EXT, devices[i], nullptr);
        if ((display != EGL_NO_DISPLAY) && eglInitialize(display, nullptr, nullptr)) {
            m_display = display;
        }
    }
    if (m_display == EGL_NO_DISPLAY) {
        *why = "EGL has no device for the node";
        return false;
    }
    const char* extensions = eglQueryString(m_display, EGL_EXTENSIONS);
    for (const char* needed : {"EGL_EXT_image_dma_buf_import_modifiers", "EGL_KHR_surfaceless_context"}) {
        if ((extensions == nullptr) || (strstr(extensions, needed) == nullptr)) {
            *why = std::string("EGL lacks ") + needed;
            return false;
        }
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint configAttributes[] = {EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE};
    const EGLint contextAttributes[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
    EGLConfig config;
    if (eglChooseConfig(m_display, configAttributes, &config, 1, &count) && (count > 0)) {
        m_context = eglCreateContext(m_display, config, EGL_NO_CONTEXT, contextAttributes);
    }
    if ((m_context == EGL_NO_CONTEXT) || !eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, m_context)) {
        *why = "no OpenGL ES 3 context";
        return false;
    }
    if (!Program()) {
        *why = "no OpenGL ES program";
        return false;
    }
    printf("EGL: %s\n", eglQueryString(m_display, EGL_VENDOR));
    return true;
}

EglReader::~EglReader() {
    if (m_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (m_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_display, m_context);
        }
        eglTerminate(m_display);
    }
}

bool EglReader::Program() {
    Gl& gl = m_gl;
    if (!Load(&gl.CreateShader, "glCreateShader") || !Load(&gl.ShaderSource, "glShaderSource") ||
        !Load(&gl.CompileShader, "glCompileShader") || !Load(&gl.CreateProgram, "glCreateProgram") ||
        !Load(&gl.AttachShader, "glAttachShader") || !Load(&gl.LinkProgram, "glLinkProgram") ||
        !Load(&gl.GetProgramiv, "glGetProgramiv") || !Load(&gl.UseProgram, "glUseProgram") ||
        !Load(&gl.GenTextures, "glGenTextures") || !Load(&gl.DeleteTextures, "glDeleteTextures") ||
        !Load(&gl.BindTexture, "glBindTexture") || !Load(&gl.TexParameteri, "glTexParameteri") ||
        !Load(&gl.TexStorage2D, "glTexStorage2D") || !Load(&gl.GenFramebuffers, "glGenFramebuffers") ||
        !Load(&gl.DeleteFramebuffers, "glDeleteFramebuffers") || !Load(&gl.BindFramebuffer, "glBindFramebuffer") ||
        !Load(&gl.FramebufferTexture2D, "glFramebufferTexture2D") ||
        !Load(&gl.CheckFramebufferStatus, "glCheckFramebufferStatus") || !Load(&gl.Viewport, "glViewport") ||
        !Load(&gl.DrawArrays, "glDrawArrays") || !Load(&gl.ReadPixels, "glReadPixels") || !Load(&gl.GetError, "glGetError") ||
        !Load(&gl.EGLImageTargetTexture2DOES, "glEGLImageTargetTexture2DOES") || !Load(&m_createImage, "eglCreateImageKHR") ||
        !Load(&m_destroyImage, "eglDestroyImageKHR") || !Load(&m_queryModifiers, "eglQueryDmaBufModifiersEXT")) {
        return false;
    }
    // One triangle over the whole picture.
    const GLchar* vertex =
        "#version 300 es\n"
        "void main() {\n"
        "    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
        "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
        "}\n";
    const GLchar* fragment =
        "#version 300 es\n"
        "precision highp float;\n"
        "precision highp int;\n"
        "uniform highp sampler2D picture;\n"
        "out highp uvec4 codes;\n"
        "void main() { codes = uvec4(texelFetch(picture, ivec2(gl_FragCoord.xy), 0) * 65535.0 + 0.5); }\n";
    m_program = gl.CreateProgram();
    for (const auto& [type, source] : {std::pair(GL_VERTEX_SHADER, vertex), std::pair(GL_FRAGMENT_SHADER, fragment)}) {
        const GLuint shader = gl.CreateShader(type);
        gl.ShaderSource(shader, 1, &source, nullptr);
        gl.CompileShader(shader);
        gl.AttachShader(m_program, shader);
    }
    gl.LinkProgram(m_program);
    GLint linked = 0;
    gl.GetProgramiv(m_program, GL_LINK_STATUS, &linked);
    return linked != 0;
}

bool EglReader::Lists(uint32_t format, uint64_t modifier) const {
    EGLint count = 0;
    if (!m_queryModifiers(m_display, static_cast<EGLint>(format), 0, nullptr, nullptr, &count)) {
        eglGetError();  // the format is unknown
        return false;
    }
    std::vector<EGLuint64KHR> modifiers(static_cast<size_t>(count));
    std::vector<EGLBoolean> external(static_cast<size_t>(count));
    m_queryModifiers(m_display, static_cast<EGLint>(format), count, modifiers.data(), external.data(), &count);
    return std::find(modifiers.begin(), modifiers.end(), modifier) != modifiers.end();
}

EGLImageKHR EglReader::Import(uint32_t format, int width, int height, uint64_t modifier, const std::vector<Plane>& planes) const {
    static constexpr EGLint kKeys[2][5] = {
        {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT, EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
         EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
        {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT, EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
         EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
    };
    std::vector<EGLint> attributes = {EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(format), EGL_WIDTH, width, EGL_HEIGHT, height};
    for (size_t i = 0; i < planes.size(); i++) {
        const EGLint values[5] = {planes[i].fd, static_cast<EGLint>(planes[i].offset), static_cast<EGLint>(planes[i].pitch),
                                  static_cast<EGLint>(modifier & 0xffffffff), static_cast<EGLint>(modifier >> 32)};
        for (size_t k = 0; k < 5; k++) {
            attributes.push_back(kKeys[i][k]);
            attributes.push_back(values[k]);
        }
    }
    attributes.push_back(EGL_NONE);
    return m_createImage(m_display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr, attributes.data());
}

std::vector<uint32_t> EglReader::Read(EGLImageKHR image, int width, int height) const {
    const Gl& gl = m_gl;
    GLuint textures[2] = {};
    GLuint framebuffer = 0;
    gl.GenTextures(2, textures);
    gl.GenFramebuffers(1, &framebuffer);
    gl.BindTexture(GL_TEXTURE_2D, textures[1]);
    gl.TexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA16UI, width, height);
    gl.BindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[1], 0);
    gl.BindTexture(GL_TEXTURE_2D, textures[0]);
    gl.EGLImageTargetTexture2DOES(GL_TEXTURE_2D, image);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.Viewport(0, 0, width, height);
    gl.UseProgram(m_program);
    std::vector<uint32_t> texels(4 * static_cast<size_t>(width) * static_cast<size_t>(height));
    if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        gl.DrawArrays(GL_TRIANGLES, 0, 3);
        gl.ReadPixels(0, 0, width, height, GL_RGBA_INTEGER, GL_UNSIGNED_INT, texels.data());
    } else {
        texels.clear();
    }
    if (gl.GetError() != 0) {
        texels.clear();
    }
    gl.DeleteFramebuffers(1, &framebuffer);
    gl.DeleteTextures(2, textures);
    return texels;
}

// Fills a surface with the samples of Sample().
VAStatus Fill(VADisplay display, VASurfaceID surface, VAImageFormat format, int bits) {
    VAImage image;
    VAStatus status = vaCreateImage(display, &format, kWidth, kHeight, &image);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    void* data = nullptr;
    status = vaMapBuffer(display, image.buf, &data);
    if (status == VA_STATUS_SUCCESS) {
        for (int plane = 0; plane < 2; plane++) {
            const int components = plane + 1;
            for (int y = 0; y < (kHeight >> plane); y++) {
                uint8_t* row = static_cast<uint8_t*>(data) + image.offsets[plane] + static_cast<size_t>(y) * image.pitches[plane];
                for (int i = 0; i < (kWidth >> plane) * components; i++) {
                    const uint32_t code = Sample(plane, i % components, i / components, y, bits);
                    if (bits == 8) {
                        row[i] = static_cast<uint8_t>(code);
                    } else {
                        const uint16_t word = static_cast<uint16_t>(code << (16 - bits));
                        memcpy(row + 2 * static_cast<size_t>(i), &word, sizeof(word));
                    }
                }
            }
        }
        vaUnmapBuffer(display, image.buf);
        status = vaPutImage(display, surface, image.image_id, 0, 0, kWidth, kHeight, 0, 0, kWidth, kHeight);
    }
    vaDestroyImage(display, image.image_id);
    return (status == VA_STATUS_SUCCESS) ? vaSyncSurface(display, surface) : status;
}

// Exports a surface on this thread, where the reader's EGL display is current, or on one without a display.
VAStatus Export(VADisplay display, VASurfaceID surface, uint32_t layers, bool withDisplay, VADRMPRIMESurfaceDescriptor* prime) {
    VAStatus status = VA_STATUS_ERROR_UNKNOWN;
    const auto run = [&] {
        status = vaExportSurfaceHandle(display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY | layers, prime);
    };
    if (withDisplay) {
        run();
    } else {
        std::thread(run).join();
    }
    return status;
}

// Exports a filled surface both ways and reads it through EGL.
void CheckExports(VADisplay display, VASurfaceID surface, uint32_t fourcc, int bits, const EglReader& egl, bool withDisplay) {
    const std::string name = Name(fourcc) + (withDisplay ? "" : ", exported without a display");
    VADRMPRIMESurfaceDescriptor prime = {};
    VAStatus status = Export(display, surface, VA_EXPORT_SURFACE_SEPARATE_LAYERS, withDisplay, &prime);
    if (status != VA_STATUS_SUCCESS) {
        Fail(name + ": vaExportSurfaceHandle with a layer for each plane: " + vaErrorStr(status));
        return;
    }
    const uint64_t modifier = prime.objects[0].drm_format_modifier;
    if ((prime.num_layers != 2) || (prime.num_objects != 1)) {
        Fail(name + ": the export has " + std::to_string(prime.num_layers) + " layers and " + std::to_string(prime.num_objects) +
             " objects, not 2 and 1");
    } else {
        for (int plane = 0; plane < 2; plane++) {
            const auto& layer = prime.layers[plane];
            const int width = kWidth >> plane, height = kHeight >> plane;
            const std::string what = name + ": plane " + std::to_string(plane) + " as " + Name(layer.drm_format);
            const EGLImageKHR image =
                egl.Import(layer.drm_format, width, height, modifier, {{prime.objects[0].fd, layer.offset[0], layer.pitch[0]}});
            if (image == EGL_NO_IMAGE_KHR) {
                char code[16];
                snprintf(code, sizeof(code), "0x%x", static_cast<unsigned>(eglGetError()));
                Fail(what + ": eglCreateImage fails with " + code);
                continue;
            }
            const std::vector<uint32_t> texels = egl.Read(image, width, height);
            egl.Destroy(image);
            if (texels.empty()) {
                Fail(what + ": OpenGL ES cannot read it");
                continue;
            }
            size_t wrong = 0, exchanged = 0;
            for (int y = 0; y < height; y++) {
                for (int x = 0; x < width; x++) {
                    const uint32_t* texel =
                        &texels[4 * (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x))];
                    // A normalized 8-bit code c reads as c / 255 = 257 * c / 65535.
                    const auto code = [&](int component) {
                        return Sample(plane, component, x, y, bits) * ((bits == 8) ? 257u : (1u << (16 - bits)));
                    };
                    wrong += (texel[0] != code(0)) || ((plane == 1) && (texel[1] != code(1)));
                    exchanged += (plane == 1) && (texel[0] == code(1)) && (texel[1] == code(0));
                }
            }
            if (wrong != 0) {
                Fail(what + ": " + std::to_string(wrong) + " of " + std::to_string(width * height) + " texels differ" +
                     ((exchanged >= wrong) ? ": Cb and Cr are exchanged" : ""));
            } else {
                printf("%s: %d texels right\n", what.c_str(), width * height);
            }
        }
    }
    close(prime.objects[0].fd);

    status = Export(display, surface, VA_EXPORT_SURFACE_COMPOSED_LAYERS, withDisplay, &prime);
    if (status != VA_STATUS_SUCCESS) {
        Fail(name + ": vaExportSurfaceHandle with both planes in one layer: " + vaErrorStr(status));
        return;
    }
    const auto& layer = prime.layers[0];
    const std::string what = name + ": both planes as " + Name(layer.drm_format);
    if (!egl.Lists(layer.drm_format, prime.objects[0].drm_format_modifier)) {
        printf("%s: not in EGL's list\n", what.c_str());
    } else {
        const EGLImageKHR image = egl.Import(
            layer.drm_format, kWidth, kHeight, prime.objects[0].drm_format_modifier,
            {{prime.objects[0].fd, layer.offset[0], layer.pitch[0]}, {prime.objects[0].fd, layer.offset[1], layer.pitch[1]}});
        if (image == EGL_NO_IMAGE_KHR) {
            eglGetError();
            Fail(what + ": EGL lists it and does not import it");
        } else {
            egl.Destroy(image);
            printf("%s: imported\n", what.c_str());
        }
    }
    close(prime.objects[0].fd);
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> nodes;
    if ((argc > 1) && (strcmp(argv[1], "auto") != 0)) {
        nodes.push_back(argv[1]);
    } else {
        for (int minor = 128; minor < 138; minor++) {
            nodes.push_back("/dev/dri/renderD" + std::to_string(minor));
        }
    }
    int fd = -1;
    VADisplay display = nullptr;
    std::string node;
    for (const std::string& candidate : nodes) {
        fd = open(candidate.c_str(), O_RDWR);
        if (fd < 0) {
            continue;
        }
        display = vaGetDisplayDRM(fd);
        int major = 0, minor = 0;
        if (display && (vaInitialize(display, &major, &minor) == VA_STATUS_SUCCESS) &&
            (strstr(vaQueryVendorString(display), "Vulkan Video VA-API driver") != nullptr)) {
            node = candidate;
            printf("%s: %s\n", node.c_str(), vaQueryVendorString(display));
            break;
        }
        if (display) {
            vaTerminate(display);
        }
        display = nullptr;
        close(fd);
        fd = -1;
    }
    if (!display) {
        printf("SKIP: no render node where vulkan_drv_video.so initializes\n");
        return 77;
    }

    int result = 77;
    EglReader egl;
    std::string why;
    if (!egl.Open(node, &why)) {
        printf("SKIP: %s\n", why.c_str());
    } else {
        std::vector<VAImageFormat> images(static_cast<size_t>(vaMaxNumImageFormats(display)));
        int imageCount = 0;
        if (vaQueryImageFormats(display, images.data(), &imageCount) != VA_STATUS_SUCCESS) {
            Fail("vaQueryImageFormats");
        }
        images.resize(static_cast<size_t>(imageCount));
        struct Format {
            uint32_t fourcc;
            unsigned int rtFormat;
            int bits;
        };
        for (const Format& format :
             {Format{VA_FOURCC_NV12, VA_RT_FORMAT_YUV420, 8}, Format{VA_FOURCC_P010, VA_RT_FORMAT_YUV420_10, 10},
              Format{VA_FOURCC_P012, VA_RT_FORMAT_YUV420_12, 12}}) {
            const std::string name = Name(format.fourcc);
            const auto image = std::find_if(images.begin(), images.end(), [&format](const VAImageFormat& candidate) {
                return candidate.fourcc == format.fourcc;
            });
            // A surface for sharing: refused where the device exports none of the format.
            VASurfaceAttrib attributes[2] = {};
            attributes[0].type = VASurfaceAttribPixelFormat;
            attributes[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
            attributes[0].value.type = VAGenericValueTypeInteger;
            attributes[0].value.value.i = static_cast<int>(format.fourcc);
            attributes[1].type = VASurfaceAttribUsageHint;
            attributes[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
            attributes[1].value.type = VAGenericValueTypeInteger;
            attributes[1].value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT;
            VASurfaceID surface = VA_INVALID_SURFACE;
            if ((image == images.end()) ||
                (vaCreateSurfaces(display, format.rtFormat, kWidth, kHeight, &surface, 1, attributes, 2) != VA_STATUS_SUCCESS)) {
                printf("%s: no surface that can be exported\n", name.c_str());
                continue;
            }
            const VAStatus status = Fill(display, surface, *image, format.bits);
            if (status != VA_STATUS_SUCCESS) {
                Fail(name + ": the surface cannot be filled: " + vaErrorStr(status));
            } else {
                for (const bool withDisplay : {true, false}) {
                    CheckExports(display, surface, format.fourcc, format.bits, egl, withDisplay);
                }
            }
            vaDestroySurfaces(display, &surface, 1);
            result = 0;
        }
        if (result == 77) {
            printf("SKIP: the device exports no surface\n");
        }
    }
    vaTerminate(display);
    close(fd);
    if (g_failures != 0) {
        printf("%d failures\n", g_failures);
        return 1;
    }
    if (result == 0) {
        printf("passed, 0 failures\n");
    }
    return result;
}

#else

int main() { return 77; }

#endif  // VA_API_SUPPORT
