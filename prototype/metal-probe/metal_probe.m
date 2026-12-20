#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalFX/MetalFX.h>
#import <IOSurface/IOSurface.h>
#import <CoreFoundation/CoreFoundation.h>
#import <dlfcn.h>
#import <fcntl.h>
#import <stdio.h>
#import <stdint.h>
#import <string.h>
#import <sys/mman.h>
#import <unistd.h>

static const char *yesNo(BOOL b) {
    return b ? "YES" : "NO";
}

static const char *argBufTierStr(MTLArgumentBuffersTier tier) {
    switch (tier) {
        case MTLArgumentBuffersTier1: return "Tier1 (0)";
        case MTLArgumentBuffersTier2: return "Tier2 (1)";
        default: return "Unknown";
    }
}

static const char *rwTexTierStr(MTLReadWriteTextureTier tier) {
    switch (tier) {
        case MTLReadWriteTextureTierNone: return "None (0)";
        case MTLReadWriteTextureTier1: return "Tier1 (1)";
        case MTLReadWriteTextureTier2: return "Tier2 (2)";
        default: return "Unknown";
    }
}

static const char *locationStr(MTLDeviceLocation loc) {
    switch (loc) {
        case MTLDeviceLocationBuiltIn: return "BuiltIn";
        case MTLDeviceLocationSlot: return "Slot";
        case MTLDeviceLocationExternal: return "External";
        case MTLDeviceLocationUnspecified: return "Unspecified";
        default: return "Unknown";
    }
}

static void probeMetalFX(id<MTLDevice> device) {
    printf("  [MetalFX]\n");
    printf("    MTLFXSpatialScalerDescriptor.supportsDevice:          %s\n",
           yesNo([MTLFXSpatialScalerDescriptor supportsDevice:device]));
    printf("    MTLFXTemporalScalerDescriptor.supportsDevice:         %s\n",
           yesNo([MTLFXTemporalScalerDescriptor supportsDevice:device]));
    printf("    MTLFXTemporalDenoisedScalerDescriptor.supportsDevice: %s\n",
           yesNo([MTLFXTemporalDenoisedScalerDescriptor supportsDevice:device]));
    printf("    MTLFXFrameInterpolatorDescriptor.supportsDevice:      %s\n",
           yesNo([MTLFXFrameInterpolatorDescriptor supportsDevice:device]));
}

static int runRenderAndIOSurfaceRoundTrip(id<MTLDevice> device) {
    printf("  [Shader Compile + Offscreen Render + IOSurface Round-Trip]\n");

    NSString *mslSource =
        @"#include <metal_stdlib>\n"
         "using namespace metal;\n"
         "struct VSOut {\n"
         "    float4 pos [[position]];\n"
         "    float2 uv;\n"
         "};\n"
         "vertex VSOut vs_main(uint vid [[vertex_id]]) {\n"
         "    float2 verts[3] = { float2(-1.0, -1.0), float2(3.0, -1.0), float2(-1.0, 3.0) };\n"
         "    VSOut out;\n"
         "    out.pos = float4(verts[vid], 0.0, 1.0);\n"
         "    out.uv = verts[vid] * 0.5 + 0.5;\n"
         "    return out;\n"
         "}\n"
         "fragment float4 fs_main(VSOut in [[stage_in]]) {\n"
         "    // Deterministic BGRA8Unorm pattern: R=0x22, G=0x66, B=0xAA, A=0xFF\n"
         "    return float4(34.0/255.0, 102.0/255.0, 170.0/255.0, 1.0);\n"
         "}\n"
         "kernel void cs_invert(texture2d<float, access::read_write> tex [[texture(0)]],\n"
         "                      uint2 gid [[thread_position_in_grid]]) {\n"
         "    if (gid.x < tex.get_width() && gid.y < tex.get_height()) {\n"
         "        float4 c = tex.read(gid);\n"
         "        tex.write(float4(1.0 - c.r, c.g, c.b, c.a), gid);\n"
         "    }\n"
         "}\n";

    NSError *err = nil;
    MTLCompileOptions *opts = [[MTLCompileOptions alloc] init];
    opts.languageVersion = MTLLanguageVersion3_1;
    id<MTLLibrary> lib = [device newLibraryWithSource:mslSource options:opts error:&err];
    if (!lib) {
        printf("    MSL 3.1 compile FAILED: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    printf("    MSL 3.1 shader library compile:  OK\n");

    // Also test MSL 3.2 if available
    if (@available(macOS 15.0, *)) {
        MTLCompileOptions *opts32 = [[MTLCompileOptions alloc] init];
        opts32.languageVersion = MTLLanguageVersion3_2;
        NSError *err32 = nil;
        id<MTLLibrary> lib32 = [device newLibraryWithSource:mslSource options:opts32 error:&err32];
        printf("    MSL 3.2 shader library compile:  %s%s\n",
               lib32 ? "OK" : "FAILED",
               err32 ? [NSString stringWithFormat:@" (%@)", err32.localizedDescription].UTF8String : "");
    }

    // Also test MSL 4.0 if available in SDK
#ifdef __MAC_26_0
    if (@available(macOS 26.0, *)) {
        MTLCompileOptions *opts40 = [[MTLCompileOptions alloc] init];
        opts40.languageVersion = MTLLanguageVersion4_0;
        NSError *err40 = nil;
        id<MTLLibrary> lib40 = [device newLibraryWithSource:mslSource options:opts40 error:&err40];
        printf("    MSL 4.0 shader library compile:  %s%s\n",
               lib40 ? "OK" : "FAILED",
               err40 ? [NSString stringWithFormat:@" (%@)", err40.localizedDescription].UTF8String : "");
    }
#endif

    id<MTLFunction> vs = [lib newFunctionWithName:@"vs_main"];
    id<MTLFunction> fs = [lib newFunctionWithName:@"fs_main"];
    id<MTLFunction> cs = [lib newFunctionWithName:@"cs_invert"];
    if (!vs || !fs || !cs) {
        printf("    Function lookup FAILED\n");
        return 1;
    }

    MTLRenderPipelineDescriptor *rpDesc = [[MTLRenderPipelineDescriptor alloc] init];
    rpDesc.vertexFunction = vs;
    rpDesc.fragmentFunction = fs;
    rpDesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> rpso = [device newRenderPipelineStateWithDescriptor:rpDesc error:&err];
    if (!rpso) {
        printf("    Render pipeline state FAILED: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    printf("    RenderPipelineState creation:    OK\n");

    id<MTLComputePipelineState> cpso = [device newComputePipelineStateWithFunction:cs error:&err];
    if (!cpso) {
        printf("    Compute pipeline state FAILED: %s\n", err.localizedDescription.UTF8String);
        return 1;
    }
    printf("    ComputePipelineState (RW tex):   OK (maxTotalThreadsPerThreadgroup=%lu)\n",
           (unsigned long)cpso.maxTotalThreadsPerThreadgroup);

    // Create an IOSurface (64x64 BGRA8, global/lookup-capable)
    const uint32_t width = 64;
    const uint32_t height = 64;
    const uint32_t bpp = 4;
    const uint32_t bytesPerRow = width * bpp;
    NSDictionary *surfProps = @{
        (id)kIOSurfaceWidth: @(width),
        (id)kIOSurfaceHeight: @(height),
        (id)kIOSurfaceBytesPerElement: @(bpp),
        (id)kIOSurfaceBytesPerRow: @(bytesPerRow),
        (id)kIOSurfacePixelFormat: @(0x42475241), // 'BGRA'
        (id)kIOSurfaceAllocSize: @(bytesPerRow * height),
    };
    IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
    if (!surf) {
        printf("    IOSurfaceCreate FAILED\n");
        return 1;
    }
    IOSurfaceID surfID = IOSurfaceGetID(surf);
    printf("    IOSurfaceCreate (64x64 BGRA8):   OK (IOSurfaceID=%u)\n", surfID);

    // Create Metal texture backed by IOSurface (storageModeManaged on discrete GPU)
    MTLTextureDescriptor *texDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                       width:width
                                                                                      height:height
                                                                                   mipmapped:NO];
    texDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    texDesc.storageMode = device.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;

    id<MTLTexture> ioTex = [device newTextureWithDescriptor:texDesc iosurface:surf plane:0];
    if (!ioTex) {
        printf("    newTextureWithDescriptor:iosurface: FAILED\n");
        CFRelease(surf);
        return 1;
    }
    printf("    MTLTexture backed by IOSurface:  OK (storageMode=%lu)\n", (unsigned long)ioTex.storageMode);

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];

    // 1) Render pass writes R=0x22, G=0x66, B=0xAA, A=0xFF
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = ioTex;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

    id<MTLRenderCommandEncoder> renc = [cb renderCommandEncoderWithDescriptor:pass];
    [renc setRenderPipelineState:rpso];
    [renc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [renc endEncoding];

    // 2) Compute pass with read_write texture inverts R -> 0xFF - 0x22 = 0xDD
    id<MTLComputeCommandEncoder> cenc = [cb computeCommandEncoder];
    [cenc setComputePipelineState:cpso];
    [cenc setTexture:ioTex atIndex:0];
    MTLSize grid = MTLSizeMake(width, height, 1);
    MTLSize tg = MTLSizeMake(8, 8, 1);
    [cenc dispatchThreads:grid threadsPerThreadgroup:tg];
    [cenc endEncoding];

    // 3) Synchronize managed texture for CPU readback via IOSurface
    if (!device.hasUnifiedMemory) {
        id<MTLBlitCommandEncoder> benc = [cb blitCommandEncoder];
        [benc synchronizeResource:ioTex];
        [benc endEncoding];
    }

    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) {
        printf("    CommandBuffer FAILED: %s\n", cb.error.localizedDescription.UTF8String);
        CFRelease(surf);
        return 1;
    }
    printf("    Offscreen render + RW compute:   OK (GPU time=%.3f ms)\n",
           (cb.GPUEndTime - cb.GPUStartTime) * 1000.0);

    // 4) Lookup IOSurface by ID (as Neptune/wsd cross-process presentation does) and verify pixels
    IOSurfaceRef lookedUp = IOSurfaceLookup(surfID);
    if (!lookedUp) {
        printf("    IOSurfaceLookup(%u): FAILED (null)\n", surfID);
        CFRelease(surf);
        return 1;
    }
    IOSurfaceLock(lookedUp, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(lookedUp);
    size_t stride = IOSurfaceGetBytesPerRow(lookedUp);
    // Check corners and center: BGRA order -> B=0xAA, G=0x66, R=0xDD, A=0xFF
    const uint8_t *px0 = base;
    const uint8_t *pxMid = base + (height / 2) * stride + (width / 2) * 4;
    BOOL match = (px0[0] == 0xAA && px0[1] == 0x66 && px0[2] == 0xDD && px0[3] == 0xFF &&
                  pxMid[0] == 0xAA && pxMid[1] == 0x66 && pxMid[2] == 0xDD && pxMid[3] == 0xFF);
    printf("    IOSurfaceLookup + CPU readback:  %s (px[0,0]=BGRA %02X %02X %02X %02X, px[32,32]=BGRA %02X %02X %02X %02X)\n",
           match ? "OK (exact match)" : "MISMATCH",
           px0[0], px0[1], px0[2], px0[3],
           pxMid[0], pxMid[1], pxMid[2], pxMid[3]);
    IOSurfaceUnlock(lookedUp, kIOSurfaceLockReadOnly, NULL);
    CFRelease(lookedUp);
    CFRelease(surf);

    // 5) Test DXMT/Neptune exact shm linear-texture path on discrete AMD GPU:
    //    shm_open -> mmap -> newBufferWithBytesNoCopy(StorageModeShared | Untracked)
    //    -> [buffer newTextureWithDescriptor:(BGRA8Unorm, RT|SR|SW) offset:0 bytesPerRow:stride]
    printf("  [DXMT-Native / Neptune SHM Linear Texture Probe]\n");
    NSUInteger linAlign = [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
    NSUInteger bufAlign = [device minimumTextureBufferAlignmentForPixelFormat:MTLPixelFormatBGRA8Unorm];
    printf("    minimumLinearTextureAlignment(BGRA8Unorm):  %lu bytes\n", (unsigned long)linAlign);
    printf("    minimumTextureBufferAlignment(BGRA8Unorm):  %lu bytes\n", (unsigned long)bufAlign);

    const NSUInteger shmW = 256, shmH = 256;
    const NSUInteger rawRow = shmW * 4;
    const NSUInteger shmStride = (linAlign > 0) ? ((rawRow + linAlign - 1) & ~(linAlign - 1)) : rawRow;
    const NSUInteger shmLogical = shmStride * shmH;
    const NSUInteger pageSz = (NSUInteger)getpagesize();
    const NSUInteger shmMappedSz = (shmLogical + pageSz - 1) & ~(pageSz - 1);

    char shmName[32];
    snprintf(shmName, sizeof(shmName), "/mprobe-%x-%06x", getpid(), arc4random() & 0xffffff);
    int shmFd = shm_open(shmName, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (shmFd >= 0) {
        shm_unlink(shmName);
        ftruncate(shmFd, (off_t)shmMappedSz);
        void *shmPtr = mmap(NULL, shmMappedSz, PROT_READ | PROT_WRITE, MAP_SHARED, shmFd, 0);
        if (shmPtr != MAP_FAILED) {
            memset(shmPtr, 0x11, shmMappedSz);
            MTLResourceOptions shmOpts = MTLResourceStorageModeShared | MTLResourceHazardTrackingModeUntracked;
            id<MTLBuffer> shmBuf = [device newBufferWithBytesNoCopy:shmPtr
                                                             length:shmMappedSz
                                                            options:shmOpts
                                                        deallocator:^(void *ptr, NSUInteger len) {
                                                            munmap(ptr, len);
                                                        }];
            printf("    shm newBufferWithBytesNoCopy(Shared):       %s (storageMode=%lu)\n",
                   shmBuf ? "OK" : "FAILED", shmBuf ? (unsigned long)shmBuf.storageMode : 99UL);

            if (shmBuf) {
                // Test A: linear texture with RenderTarget | ShaderRead | StorageModeShared (what dxmt-native does!)
                MTLTextureDescriptor *ltDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                  width:shmW
                                                                                                 height:shmH
                                                                                              mipmapped:NO];
                ltDesc.storageMode = MTLStorageModeShared;
                ltDesc.resourceOptions = shmOpts;
                ltDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> ltShared = [shmBuf newTextureWithDescriptor:ltDesc offset:0 bytesPerRow:shmStride];
                printf("    [shmBuf newTexture](Shared, RT|SR):         %s\n", ltShared ? "OK" : "FAILED");

                // Test B: render directly into ltShared and check shmPtr coherency (without synchronizeResource!)
                if (ltShared) {
                    id<MTLCommandBuffer> cb2 = [queue commandBuffer];
                    MTLRenderPassDescriptor *p2 = [MTLRenderPassDescriptor renderPassDescriptor];
                    p2.colorAttachments[0].texture = ltShared;
                    p2.colorAttachments[0].loadAction = MTLLoadActionClear;
                    p2.colorAttachments[0].storeAction = MTLStoreActionStore;
                    p2.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
                    id<MTLRenderCommandEncoder> re2 = [cb2 renderCommandEncoderWithDescriptor:p2];
                    [re2 setRenderPipelineState:rpso];
                    [re2 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [re2 endEncoding];
                    [cb2 commit];
                    [cb2 waitUntilCompleted];
                    const uint8_t *sp = (const uint8_t *)shmPtr;
                    BOOL shmRenderMatch = (!cb2.error && sp[0] == 0xAA && sp[1] == 0x66 && sp[2] == 0x22 && sp[3] == 0xFF);
                    printf("    Render->shmLinearTex->CPU mmap readback:    %s (err=%s, px=BGRA %02X %02X %02X %02X)\n",
                           shmRenderMatch ? "OK (coherent!)" : "FAILED/INCOHERENT",
                           cb2.error ? cb2.error.localizedDescription.UTF8String : "none",
                           sp[0], sp[1], sp[2], sp[3]);
                }

                // Test C: ShaderRead-only linear texture (in case RT fails)
                ltDesc.usage = MTLTextureUsageShaderRead;
                id<MTLTexture> ltRO = [shmBuf newTextureWithDescriptor:ltDesc offset:0 bytesPerRow:shmStride];
                printf("    [shmBuf newTexture](Shared, SR-only):       %s\n", ltRO ? "OK" : "FAILED");

                // Test D: Blit from Private RT texture -> shmBuf (fallback path if linear RT unsupported)
                MTLTextureDescriptor *privDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                    width:shmW
                                                                                                   height:shmH
                                                                                                mipmapped:NO];
                privDesc.storageMode = MTLStorageModePrivate;
                privDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                id<MTLTexture> privTex = [device newTextureWithDescriptor:privDesc];
                if (privTex) {
                    memset(shmPtr, 0x00, shmMappedSz);
                    id<MTLCommandBuffer> cb3 = [queue commandBuffer];
                    MTLRenderPassDescriptor *p3 = [MTLRenderPassDescriptor renderPassDescriptor];
                    p3.colorAttachments[0].texture = privTex;
                    p3.colorAttachments[0].loadAction = MTLLoadActionClear;
                    p3.colorAttachments[0].storeAction = MTLStoreActionStore;
                    id<MTLRenderCommandEncoder> re3 = [cb3 renderCommandEncoderWithDescriptor:p3];
                    [re3 setRenderPipelineState:rpso];
                    [re3 drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                    [re3 endEncoding];
                    id<MTLBlitCommandEncoder> be3 = [cb3 blitCommandEncoder];
                    [be3 copyFromTexture:privTex
                             sourceSlice:0
                             sourceLevel:0
                            sourceOrigin:MTLOriginMake(0, 0, 0)
                              sourceSize:MTLSizeMake(shmW, shmH, 1)
                                toBuffer:shmBuf
                       destinationOffset:0
                  destinationBytesPerRow:shmStride
                destinationBytesPerImage:shmLogical];
                    [be3 endEncoding];
                    [cb3 commit];
                    [cb3 waitUntilCompleted];
                    const uint8_t *sp3 = (const uint8_t *)shmPtr;
                    BOOL blitMatch = (!cb3.error && sp3[0] == 0xAA && sp3[1] == 0x66 && sp3[2] == 0x22 && sp3[3] == 0xFF);
                    printf("    PrivateRT->Blit->shmBuf->CPU mmap readback: %s (px=BGRA %02X %02X %02X %02X)\n",
                           blitMatch ? "OK (coherent!)" : "FAILED",
                           sp3[0], sp3[1], sp3[2], sp3[3]);
                }
            } else {
                munmap(shmPtr, shmMappedSz);
            }
        }
        close(shmFd);
    }

    // Test E: IOSurface with StorageModeShared on discrete GPU (check if rejected)
    IOSurfaceRef surf2 = IOSurfaceCreate((__bridge CFDictionaryRef)surfProps);
    if (surf2) {
        MTLTextureDescriptor *sharedIoDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                                width:width
                                                                                               height:height
                                                                                            mipmapped:NO];
        sharedIoDesc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        sharedIoDesc.storageMode = MTLStorageModeShared;
        id<MTLTexture> sharedIoTex = [device newTextureWithDescriptor:sharedIoDesc iosurface:surf2 plane:0];
        printf("    IOSurface MTLTexture(StorageModeShared):    %s\n", sharedIoTex ? "OK" : "FAILED (Managed required)");
        CFRelease(surf2);
    }

    return match ? 0 : 1;
}

int main(int argc, const char *argv[]) {
    (void)argc;
    (void)argv;
    @autoreleasepool {
        NSOperatingSystemVersion osVer = [[NSProcessInfo processInfo] operatingSystemVersion];
        printf("=== macOS Metal Capability Probe ===\n");
        printf("OS Version: macOS %ld.%ld.%ld (%s)\n",
               (long)osVer.majorVersion, (long)osVer.minorVersion, (long)osVer.patchVersion,
               [[NSProcessInfo processInfo] operatingSystemVersionString].UTF8String);

        NSArray<id<MTLDevice>> *devices = MTLCopyAllDevices();
        printf("MTLDevice count: %lu\n\n", (unsigned long)devices.count);

        int rc = 0;
        for (NSUInteger i = 0; i < devices.count; i++) {
            id<MTLDevice> d = devices[i];
            printf("Device [%lu]: %s\n", (unsigned long)i, d.name.UTF8String);
            printf("  registryID:                       0x%llx\n", (unsigned long long)d.registryID);
            printf("  location:                         %s (locationNumber=%lu)\n",
                   locationStr(d.location), (unsigned long)d.locationNumber);
            printf("  architecture.name:                %s\n",
                   d.architecture ? d.architecture.name.UTF8String : "(null)");
            printf("  isLowPower / isRemovable / isHeadless: %s / %s / %s\n",
                   yesNo(d.isLowPower), yesNo(d.isRemovable), yesNo(d.isHeadless));
            printf("  peerGroupID / peerCount:          0x%llx / %u\n",
                   (unsigned long long)d.peerGroupID, d.peerCount);

            printf("  [GPU Families]\n");
            printf("    MTLGPUFamilyMac2:               %s\n", yesNo([d supportsFamily:MTLGPUFamilyMac2]));
            printf("    MTLGPUFamilyCommon1:            %s\n", yesNo([d supportsFamily:MTLGPUFamilyCommon1]));
            printf("    MTLGPUFamilyCommon2:            %s\n", yesNo([d supportsFamily:MTLGPUFamilyCommon2]));
            printf("    MTLGPUFamilyCommon3:            %s\n", yesNo([d supportsFamily:MTLGPUFamilyCommon3]));
            printf("    MTLGPUFamilyMetal3:             %s\n", yesNo([d supportsFamily:MTLGPUFamilyMetal3]));
#ifdef __MAC_26_0
            if (@available(macOS 26.0, *)) {
                printf("    MTLGPUFamilyMetal4:             %s\n", yesNo([d supportsFamily:MTLGPUFamilyMetal4]));
            }
#endif
            printf("    MTLGPUFamilyApple7:             %s\n", yesNo([d supportsFamily:MTLGPUFamilyApple7]));
            printf("    MTLGPUFamilyApple8:             %s\n", yesNo([d supportsFamily:MTLGPUFamilyApple8]));

            printf("  [Memory & Buffer Limits]\n");
            printf("    hasUnifiedMemory:               %s\n", yesNo(d.hasUnifiedMemory));
            printf("    recommendedMaxWorkingSetSize:   %llu bytes (%.2f GiB)\n",
                   (unsigned long long)d.recommendedMaxWorkingSetSize,
                   (double)d.recommendedMaxWorkingSetSize / (1024.0 * 1024.0 * 1024.0));
            printf("    maxBufferLength:                %llu bytes (%.2f GiB)\n",
                   (unsigned long long)d.maxBufferLength,
                   (double)d.maxBufferLength / (1024.0 * 1024.0 * 1024.0));
            printf("    maxTransferRate:                %llu B/s (%.2f GB/s)\n",
                   (unsigned long long)d.maxTransferRate,
                   (double)d.maxTransferRate / 1e9);
            printf("    maxThreadgroupMemoryLength:     %lu bytes\n",
                   (unsigned long)d.maxThreadgroupMemoryLength);
            MTLSize maxTG = d.maxThreadsPerThreadgroup;
            printf("    maxThreadsPerThreadgroup:       %lu x %lu x %lu\n",
                   (unsigned long)maxTG.width, (unsigned long)maxTG.height, (unsigned long)maxTG.depth);

            printf("  [Feature Support (DXMT / MoltenVK critical)]\n");
            printf("    argumentBuffersSupport:         %s\n", argBufTierStr(d.argumentBuffersSupport));
            printf("    maxArgumentBufferSamplerCount:  %lu\n", (unsigned long)d.maxArgumentBufferSamplerCount);
            printf("    readWriteTextureSupport:        %s\n", rwTexTierStr(d.readWriteTextureSupport));
            printf("    supports32BitFloatFiltering:    %s\n", yesNo(d.supports32BitFloatFiltering));
            printf("    supports32BitMSAA:              %s\n", yesNo(d.supports32BitMSAA));
            printf("    supportsBCTextureCompression:   %s\n", yesNo(d.supportsBCTextureCompression));
            printf("    supportsQueryTextureLOD:        %s\n", yesNo(d.supportsQueryTextureLOD));
            printf("    supportsDepth24Stencil8PixelFormat: %s\n", yesNo(d.isDepth24Stencil8PixelFormatSupported));
            printf("    supportsRasterOrderGroups:      %s\n", yesNo(d.areRasterOrderGroupsSupported));
            printf("    supportsProgrammableSamplePositions: %s\n", yesNo(d.areProgrammableSamplePositionsSupported));
            printf("    supportsRaytracing:             %s\n", yesNo(d.supportsRaytracing));
            printf("    supportsRaytracingFromRender:   %s\n", yesNo(d.supportsRaytracingFromRender));
            printf("    supportsPrimitiveMotionBlur:    %s\n", yesNo(d.supportsPrimitiveMotionBlur));
            printf("    supportsFunctionPointers:       %s\n", yesNo(d.supportsFunctionPointers));
            printf("    supportsFunctionPointersFromRender: %s\n", yesNo(d.supportsFunctionPointersFromRender));
            printf("    supportsDynamicLibraries:       %s\n", yesNo(d.supportsDynamicLibraries));
            printf("    supportsRenderDynamicLibraries: %s\n", yesNo(d.supportsRenderDynamicLibraries));
            printf("    supportsShaderBarycentricCoordinates: %s\n", yesNo(d.supportsShaderBarycentricCoordinates));
            printf("    supportsPullModelInterpolation: %s\n", yesNo(d.supportsPullModelInterpolation));
            printf("    supportsTextureSampleCount(1,2,4,8): %s/%s/%s/%s\n",
                   yesNo([d supportsTextureSampleCount:1]),
                   yesNo([d supportsTextureSampleCount:2]),
                   yesNo([d supportsTextureSampleCount:4]),
                   yesNo([d supportsTextureSampleCount:8]));

            // Check Metal 4 command queue / residency set if available
            if (@available(macOS 15.0, *)) {
                MTLResidencySetDescriptor *rsDesc = [[MTLResidencySetDescriptor alloc] init];
                rsDesc.initialCapacity = 16;
                NSError *rsErr = nil;
                id<MTLResidencySet> rset = [d newResidencySetWithDescriptor:rsDesc error:&rsErr];
                printf("    MTLResidencySet creation:       %s%s\n",
                       rset ? "OK" : "FAILED",
                       rsErr ? [NSString stringWithFormat:@" (%@)", rsErr.localizedDescription].UTF8String : "");
            }

            probeMetalFX(d);
            rc |= runRenderAndIOSurfaceRoundTrip(d);
            printf("\n");
        }
        return rc;
    }
}
