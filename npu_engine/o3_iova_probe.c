#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <dlfcn.h>

typedef int (*p_midaDeviceGet)(void**, uint32_t, const void*);
typedef int (*p_midaDeviceRelease)(void*);
typedef int (*p_midaMemoryAlloc)(void**, void*, size_t, uint32_t, uint32_t, const char*);
typedef int (*p_midaMemoryFree)(void*);
typedef uint64_t (*p_midaMemoryGetVa)(void*);
typedef void* (*p_midaMemoryGetPtr)(void*);
typedef int (*p_midaStreamCreate)(void**, void*, const void*);
typedef int (*p_midaStreamDestroy)(void*);
typedef int (*p_midaSubgraphCreate)(void**, void*, const void*);
typedef int (*p_midaSubgraphDestroy)(void*);
typedef int (*p_midaSubgraphInstantiate)(void**, void*, const void*);
typedef int (*p_midaSubgraphExecDestroy)(void*);
typedef int (*p_midaStreamLaunch)(void*, const void*, void*);
typedef int (*p_xnnlCreate)(void**, void*);
typedef int (*p_xnnlDestroy)(void*);
typedef int (*p_xnnlCreateTD)(void**);
typedef int (*p_xnnlDestroyTD)(void*);
typedef int (*p_xnnlSetTD)(void*, const int32_t*, uint32_t, int, int, int, void*);
typedef int (*p_xnnlMatmul)(void*, void*, void*, uint64_t, void*, uint64_t, void*, uint64_t, uint64_t, uint64_t, void*, uint64_t, void*, uint8_t, uint32_t);
typedef struct { uint32_t cu_num, perf; float ddr_ratio; uint32_t fw_timeout; const char* name; } midaLaunchConfig;

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    void* hx = dlopen("/vendor/lib64/libxnnl.so", RTLD_NOW | RTLD_GLOBAL);
    void* hu = dlopen("/vendor/lib64/libxnumd.so", RTLD_NOW | RTLD_GLOBAL);
    p_midaDeviceGet fnGet = dlsym(hu,"midaDeviceGet");
    p_midaDeviceRelease fnRel = dlsym(hu,"midaDeviceRelease");
    p_midaMemoryAlloc fnMA = dlsym(hu,"midaMemoryAlloc");
    p_midaMemoryFree fnMF = dlsym(hu,"midaMemoryFree");
    p_midaMemoryGetVa fnMV = dlsym(hu,"midaMemoryGetDeviceVa");
    p_midaMemoryGetPtr fnMP = dlsym(hu,"midaMemoryGetPtr");
    p_midaStreamCreate fnSC = dlsym(hu,"midaStreamCreate");
    p_midaStreamDestroy fnSD = dlsym(hu,"midaStreamDestroy");
    p_midaSubgraphCreate fnSGC = dlsym(hu,"midaSubgraphCreate");
    p_midaSubgraphDestroy fnSGD = dlsym(hu,"midaSubgraphDestroy");
    p_midaSubgraphInstantiate fnSGI = dlsym(hu,"midaSubgraphInstantiate");
    p_midaSubgraphExecDestroy fnSGED = dlsym(hu,"midaSubgraphExecDestroy");
    p_midaStreamLaunch fnLaunch = dlsym(hu,"midaStreamLaunchSubgraph");
    p_xnnlCreate fnXC = dlsym(hx,"xnnlCreate");
    p_xnnlDestroy fnXD = dlsym(hx,"xnnlDestroy");
    p_xnnlCreateTD fnCTD = dlsym(hx,"xnnlCreateTensorDescriptor");
    p_xnnlDestroyTD fnDTD = dlsym(hx,"xnnlDestroyTensorDescriptor");
    p_xnnlSetTD fnSTD = dlsym(hx,"xnnlSetTensorDescriptor");
    p_xnnlMatmul fnMM = dlsym(hx,"xnnlMatmulCreateGraph");

    uint32_t cfg[16]={0}; cfg[0]=5;
    void *dev=NULL, *stream=NULL, *xh=NULL;
    fnGet(&dev, 0, cfg);
    uint32_t scfg[16]={0}; fnSC(&stream, dev, scfg);
    fnXC(&xh, dev);

    // 1. Check capacity of f1=0..7, f2=0..3 with 64MB chunks
    printf("=== Capacity probe (64MB chunks, up to 28 = 1792MB) ===\n");
    for (uint32_t f1 = 0; f1 <= 7; f1++) {
        void* arr[32] = {0};
        int cnt = 0;
        uint64_t v0 = 0, vl = 0, mcu0 = 0;
        for (int i = 0; i < 28; i++) {
            int rc = fnMA(&arr[i], dev, 64*1024*1024, f1, 0, "cap");
            if (rc != 0 || !arr[i]) break;
            if (i == 0) { v0 = fnMV(arr[i]); mcu0 = ((uint64_t*)arr[i])[4]; }
            vl = fnMV(arr[i]);
            cnt++;
        }
        printf("f1=%u f2=0: cnt=%2d (%4d MB) va0=0x%lx val=0x%lx mcu0=0x%lx\n",
               f1, cnt, cnt*64, (unsigned long)v0, (unsigned long)vl, (unsigned long)mcu0);
        for (int i = 0; i < cnt; i++) fnMF(arr[i]);
    }
    // Also test f2=1,2,3 for f1=0 and f1=7
    for (uint32_t f1 = 0; f1 <= 7; f1 += 7) {
        for (uint32_t f2 = 1; f2 <= 3; f2++) {
            void* arr[32] = {0};
            int cnt = 0;
            uint64_t v0 = 0, mcu0 = 0;
            for (int i = 0; i < 28; i++) {
                int rc = fnMA(&arr[i], dev, 64*1024*1024, f1, f2, "cap");
                if (rc != 0 || !arr[i]) break;
                if (i == 0) { v0 = fnMV(arr[i]); mcu0 = ((uint64_t*)arr[i])[4]; }
                cnt++;
            }
            printf("f1=%u f2=%u: cnt=%2d (%4d MB) va0=0x%lx mcu0=0x%lx\n",
                   f1, f2, cnt, cnt*64, (unsigned long)v0, (unsigned long)mcu0);
            for (int i = 0; i < cnt; i++) fnMF(arr[i]);
        }
    }
    // Test if f1=0..6 works with matmul.elf (1x64 @ 64x64)
    printf("=== Matmul compat probe ===\n");
    for (uint32_t f1 = 0; f1 <= 7; f1++) {
        void *mA=NULL,*mB=NULL,*mC=NULL;
        if (fnMA(&mA,dev,65536,f1,0,"A")!=0 || fnMA(&mB,dev,65536,f1,0,"B")!=0 || fnMA(&mC,dev,65536,f1,0,"C")!=0) {
            printf("f1=%u alloc fail\n", f1); continue;
        }
        int8_t* pA = fnMP(mA); int8_t* pB = fnMP(mB); float* pC = fnMP(mC);
        if (pA && pB && pC) {
            memset(pA, 1, 64); memset(pB, 2, 64*64); memset(pC, 0, 64*4);
            int32_t dA[4]={1,1,1,64}, dB[4]={1,1,64,64}, dC[4]={1,1,1,64};
            uint64_t es[3]={0};
            void *tA,*tB,*tC,*sg,*sge; fnCTD(&tA);fnCTD(&tB);fnCTD(&tC);
            fnSTD(tA,dA,4,2,4,0,es); fnSTD(tB,dB,4,2,4,0,es); fnSTD(tC,dC,4,2,0,0,es);
            uint32_t sgcfg[16]={0}, ecfg[16]={0};
            fnSGC(&sg,dev,sgcfg);
            int rmm = fnMM(xh,sg,tA,fnMV(mA),tB,fnMV(mB),NULL,0,0,0,tC,fnMV(mC),NULL,0,0);
            int rsi = (rmm==0) ? fnSGI(&sge,sg,ecfg) : -1;
            midaLaunchConfig lc={4,5,0.0f,5000,"t"};
            int rl = (rsi==0) ? fnLaunch(sge,&lc,stream) : -1;
            printf("f1=%u: rmm=%d rsi=%d rl=%d C[0]=%.1f\n", f1, rmm, rsi, rl, pC[0]);
            if (rsi==0) fnSGED(sge);
            fnSGD(sg); fnDTD(tA);fnDTD(tB);fnDTD(tC);
        } else printf("f1=%u null ptr\n", f1);
        fnMF(mA); fnMF(mB); fnMF(mC);
    }
    fnXD(xh); fnSD(stream); fnRel(dev);
    return 0;
}
