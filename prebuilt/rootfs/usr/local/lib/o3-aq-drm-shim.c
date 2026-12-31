// o3_aq_drm_shim.c — prevent Aquamarine's spurious "secondary renderer" retries on the
// single-GPU Direct-DRM session (Venus/Zink EGL exposes only a software EGLDevice, not a
// DRM device file, so CDRMRenderer::attempt() can never match /dev/dri/card0).
//
// Aquamarine 0.16.0 CDRMBackend::updateSecondaryRendererState() calls initMgpu() whenever
// primary is null and no secondary renderer is cached. On a single-GPU session `shouldBlit()`
// is false (primary is null), so the secondary renderer is never used; yet every DRM commit
// retries EGL device enumeration and logs three error lines per frame (~200 KB/s), bloating
// Hyprland's log and wasting CPU.
//
// This LD_PRELOAD shim interposes the mangled Aquamarine symbol and returns true immediately
// when `primary` is null (same check as CDRMBackend::shouldBlit()), leaving multi-GPU
// setups untouched.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

typedef bool (*update_secondary_fn)(void *self, void *deferred);

bool _ZN10Aquamarine11CDRMBackend28updateSecondaryRendererStateEPSt6vectorIN9Hyprutils6Memory14CSharedPointerINS_6CDRMFBEEESaIS6_EE(
    void *self, void *deferred)
{
    static update_secondary_fn real_fn = NULL;
    static int disabled = -1;

    if (disabled < 0) {
        const char *e = getenv("O3_AQ_DRM_SHIM");
        disabled = (e && e[0] == '0') ? 1 : 0;
    }

    if (!disabled && self) {
        // CDRMBackend layout in aquamarine 0.16.0 (matches CDRMBackend::shouldBlit()):
        //   +112: CWeakPointer<CDRMBackend> primary
        //         (weak control block pointer; raw ptr at +16)
        void *weak = *(void **)((char *)self + 112);
        if (!weak || !*(void **)((char *)weak + 16))
            return true; /* single-GPU: no secondary renderer needed */
    }

    if (!real_fn)
        real_fn = (update_secondary_fn)dlsym(RTLD_NEXT,
            "_ZN10Aquamarine11CDRMBackend28updateSecondaryRendererStateEPSt6vectorIN9Hyprutils6Memory14CSharedPointerINS_6CDRMFBEEESaIS6_EE");
    if (!real_fn)
        return true;
    return real_fn(self, deferred);
}
