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

/* What SurfaceFlinger's RenderEngine does when it has to compose a video
 * layer on the GPU: allocate a buffer in the video format and import it as a
 * GL texture through EGL.  Prints the step that fails, if any.
 *
 * usage: yuvimport_test [format] [width] [height] [usage-set]
 *   usage-set 0: GPU_SAMPLED_IMAGE, 1: + GPU_FRAMEBUFFER,
 *               2: + COMPOSER_OVERLAY (what a decoder writes for the display)
 */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <android/hardware_buffer.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const int fmt = argc > 1 ? (int)strtol(argv[1], NULL, 0) : AHARDWAREBUFFER_FORMAT_Y8Cb8Cr8_420;
    const int w = argc > 2 ? atoi(argv[2]) : 1080;
    const int h = argc > 3 ? atoi(argv[3]) : 1920;
    const int usage_set = argc > 4 ? atoi(argv[4]) : 0;
    uint64_t usage = AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
    if (usage_set >= 1) usage |= AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
    if (usage_set >= 2) usage |= AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

    AHardwareBuffer_Desc desc = {
        .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1,
        .format = fmt, .usage = usage,
    };
    AHardwareBuffer* ahb = NULL;
    int r = AHardwareBuffer_allocate(&desc, &ahb);
    printf("AHardwareBuffer_allocate(format %d, %dx%d, usage 0x%llx): %d\n", fmt, w, h,
           (unsigned long long)usage, r);
    if (r != 0 || ahb == NULL) return 1;

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor)) {
        printf("eglInitialize failed: 0x%04x\n", eglGetError());
        return 1;
    }
    printf("EGL %d.%d, vendor %s, version %s\n", major, minor,
           eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION));

    const EGLint config_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE,
    };
    EGLConfig config = NULL;
    EGLint n = 0;
    if (!eglChooseConfig(dpy, config_attrs, &config, 1, &n) || n != 1) {
        printf("eglChooseConfig failed: 0x%04x\n", eglGetError());
        return 1;
    }
    const EGLint surface_attrs[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface surface = eglCreatePbufferSurface(dpy, config, surface_attrs);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, ctx_attrs);
    if (!eglMakeCurrent(dpy, surface, surface, ctx)) {
        printf("eglMakeCurrent failed: 0x%04x\n", eglGetError());
        return 1;
    }
    printf("GL_RENDERER: %s\n", (const char*)glGetString(GL_RENDERER));

    EGLClientBuffer client_buffer = eglGetNativeClientBufferANDROID(ahb);
    printf("eglGetNativeClientBufferANDROID: %p\n", client_buffer);
    while (glGetError() != GL_NO_ERROR) {}

    const EGLint image_attrs[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    eglGetError();
    EGLImageKHR image = eglCreateImageKHR(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID,
                                          client_buffer, image_attrs);
    const EGLint egl_err = eglGetError();
    printf("eglCreateImageKHR: %p, eglGetError 0x%04x\n", (void*)image, egl_err);
    if (image == EGL_NO_IMAGE_KHR) return 2;

    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, texture);
    glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, image);
    printf("glEGLImageTargetTexture2DOES(EXTERNAL_OES): glError 0x%04x\n", glGetError());

    return 0;
}
