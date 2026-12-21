/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/* Sample a YUV (NV12) gralloc buffer through the GPU the way SurfaceFlinger
 * does when it composites a video layer, and read the color back.  The buffer
 * is filled with a flat YCbCr color first: BT.601 limited range.
 * usage: yuvrender_test [width height] */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

static const char* kVertex = "attribute vec2 aPos; varying vec2 vUV;"
    "void main() { vUV = aPos * 0.5 + 0.5; gl_Position = vec4(aPos, 0.0, 1.0); }";
static const char* kFragment = "#extension GL_OES_EGL_image_external : require\n"
    "precision mediump float; varying vec2 vUV; uniform samplerExternalOES sTex;"
    "void main() { gl_FragColor = texture2D(sTex, vUV); }";

static GLuint compile(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        printf("shader compile failed: %s\n", log);
    }
    return sh;
}

static void fill(AHardwareBuffer* ahb, int w, int h, uint8_t y, uint8_t cb, uint8_t cr) {
    AHardwareBuffer_Planes planes;
    memset(&planes, 0, sizeof(planes));
    if (AHardwareBuffer_lockPlanes(ahb, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, &planes) != 0) {
        printf("FAIL lockPlanes\n");
        return;
    }
    for (uint32_t row = 0; row < (uint32_t)h; row++)
        memset((uint8_t*)planes.planes[0].data + row * planes.planes[0].rowStride, y, (size_t)w);
    /* NV12: plane 1 is interleaved CbCr.  Fully planar: planes 1 and 2 are Cb and Cr. */
    for (uint32_t row = 0; row < (uint32_t)h / 2; row++) {
        for (uint32_t col = 0; col < (uint32_t)w / 2; col++) {
            if (planes.planeCount == 2) {
                uint8_t* uv = (uint8_t*)planes.planes[1].data + row * planes.planes[1].rowStride + col * 2;
                uv[0] = cb;
                uv[1] = cr;
            } else {
                uint8_t* cbp = (uint8_t*)planes.planes[1].data + row * planes.planes[1].rowStride +
                               col * planes.planes[1].pixelStride;
                uint8_t* crp = (uint8_t*)planes.planes[2].data + row * planes.planes[2].rowStride +
                               col * planes.planes[2].pixelStride;
                *cbp = cb;
                *crp = cr;
            }
        }
    }
    AHardwareBuffer_unlock(ahb, NULL);
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const int w = argc > 2 ? atoi(argv[1]) : 1080;
    const int h = argc > 2 ? atoi(argv[2]) : 1920;

    AHardwareBuffer_Desc desc = {
        .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1,
        .format = AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420,
        .usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN,
    };
    AHardwareBuffer* ahb = NULL;
    int r = AHardwareBuffer_allocate(&desc, &ahb);
    printf("AHardwareBuffer_allocate(YCbCr_420_888 %dx%d): %d\n", w, h, r);
    CHECK(r == 0 && ahb != NULL);

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(eglInitialize(dpy, NULL, NULL));
    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE,
    };
    EGLConfig config = NULL;
    EGLint n = 0;
    CHECK(eglChooseConfig(dpy, config_attrs, &config, 1, &n) && n == 1);
    const EGLint surface_attrs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface surface = eglCreatePbufferSurface(dpy, config, surface_attrs);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctx_attrs);
    CHECK(eglMakeCurrent(dpy, surface, surface, ctx));
    printf("GL_RENDERER: %s\n", (const char*)glGetString(GL_RENDERER));

    GLuint prog = glCreateProgram();
    glAttachShader(prog, compile(GL_VERTEX_SHADER, kVertex));
    glAttachShader(prog, compile(GL_FRAGMENT_SHADER, kFragment));
    glBindAttribLocation(prog, 0, "aPos");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    CHECK(linked);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "sTex"), 0);

    const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
    glEnableVertexAttribArray(0);

    while (glGetError() != GL_NO_ERROR) {}
    EGLClientBuffer client_buffer = eglGetNativeClientBufferANDROID(ahb);
    const EGLint image_attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLImageKHR image = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                          client_buffer, image_attrs);
    printf("eglCreateImageKHR: %p, eglGetError 0x%04x\n", (void*)image, eglGetError());
    CHECK(image != EGL_NO_IMAGE_KHR);
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);
    const GLenum bind_err = glGetError();
    printf("glEGLImageTargetTexture2DOES: glError 0x%04x\n", bind_err);
    CHECK(bind_err == GL_NO_ERROR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    const struct { const char* name; uint8_t y, cb, cr; } colors[] = {
        { "black", 16, 128, 128 }, { "white", 235, 128, 128 }, { "red", 81, 90, 240 },
        { "gray", 126, 128, 128 },
    };
    int failures = 0;
    for (size_t c = 0; c < sizeof(colors) / sizeof(colors[0]); c++) {
        fill(ahb, w, h, colors[c].y, colors[c].cb, colors[c].cr);

        glViewport(0, 0, 16, 16);
        glClearColor(0, 1, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        unsigned char px[4] = { 0, 0, 0, 0 };
        glReadPixels(8, 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
        const GLenum draw_err = glGetError();
        printf("%-6s YUV(%3d,%3d,%3d) -> RGBA(%3d,%3d,%3d) glError 0x%04x\n", colors[c].name,
               colors[c].y, colors[c].cb, colors[c].cr, px[0], px[1], px[2], draw_err);
        if (draw_err != GL_NO_ERROR) failures++;
    }
    printf("%s\n", failures ? "FAILURES" : "done");
    return failures != 0;
}
