// macOS: the GPU thread's OpenGL context, CGL's own and with no drawable, as
// that thread only draws into FBOs. SDL would tie it to a window, whose view
// belongs to the main thread (which waits on this one meanwhile).
#define GL_SILENCE_DEPRECATION
#include <OpenGL/OpenGL.h>

#include <cstdio>

// Made current on the calling thread. share: the window's CGL context (not
// current on any thread meanwhile), or null for an off-screen run.
bool tw_cgl_make_context(void *share) {
    auto *with = static_cast<CGLContextObj>(share);
    CGLPixelFormatObj pf = with ? CGLRetainPixelFormat(CGLGetPixelFormat(with)) : nullptr;
    if (!pf) {
        const CGLPixelFormatAttribute want[] = {
            kCGLPFAOpenGLProfile, static_cast<CGLPixelFormatAttribute>(kCGLOGLPVersion_3_2_Core),
            kCGLPFAColorSize, static_cast<CGLPixelFormatAttribute>(24),
            kCGLPFAAccelerated, static_cast<CGLPixelFormatAttribute>(0)};
        GLint n = 0;
        CGLChoosePixelFormat(want, &pf, &n);
    }
    CGLContextObj ctx = nullptr;
    CGLError err = pf ? CGLCreateContext(pf, with, &ctx) : kCGLBadPixelFormat;
    if (pf) CGLReleasePixelFormat(pf);
    if (err == kCGLNoError) err = CGLSetCurrentContext(ctx);
    if (err != kCGLNoError) std::fprintf(stderr, "[GFX] CGL context: %s\n", CGLErrorString(err));
    return err == kCGLNoError;
}

// The CGL context current on this thread.
void *tw_cgl_current() { return CGLGetCurrentContext(); }
