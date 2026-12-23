# NativeMetal (vendored subset) — M1 basis for S10 / Mali

- Origin: <https://github.com/UniXNU/NativeMetal>
- Pinned commit: `7b8620cbd28a257d87d67d1ce3298dd4ad7f8911` (2026-12-22, Merge PR #96)
- License: BSD-2-Clause-Patent (`LICENSE`); each copied file keeps its upstream SPDX header. Do not remove them.
- Purpose: use NativeMetal's complete Metal frontend as the long-term basis for HakiOS S10 (Exynos 9820 / Mali-G76, iOS 16.5). The Adreno GPU backend is **not** used here; M1 links the frontend against a bring-up stub backend. The Mali backend (Bifrost planner/emitter/kernel transport) comes later.

## Imported from upstream (unchanged unless listed under local patches)

| Path | Notes |
|---|---|
| `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm` | Complete Metal object graph / queues / encoders / IOSurface / reflection / cache; **locally patched**, see `port/upstream.patch` |
| `objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h` | FFI contract between the ObjC++ frontend and the Rust backend |
| `objc/NativeAdrenoMetalV2/NativeMetalXR10.h` | XR10 format constants |
| `objc/NativeAdrenoMetalV2/RustPacBoundary.c` | Upstream PAC trampoline source (kept for reference; not compiled in M1) |
| `schema/include/native_metal/*.h` | C ABI structs/enums used by the frontend and PM4 headers |
| `cpp/pm4-a740/include/pm4_a740/*.h,*.hpp` | Adreno PM4/UBWC/descriptor declarations (headers only; `third_party/mesa-registers/generated` is not imported and is not needed by the M1 frontend compile) |
| `cpp/air-to-nir/include/air_to_nir/{air_to_nir_cabi.h,air_cache_cabi.h,mtlb_parser.hpp}` + `cpp/air-to-nir/src/mtlb_parser.cpp` | Upstream AIR C ABI header, cache ABI header, and self-contained MTLB/FAT32 + LLVM bitcode parser (real `nm_air_metallib_list_functions` in M2a); BSD-2-Clause-Patent |
| `port/nm_air_m2_bridge.cpp` | HakiOS M2b/M3 bridge: real AIR metadata/functions via `mtlb_parser.cpp`; real `nm_air_compile` / reflection / function constants / argument buffer via `dlopen("/redwood/lib/libhakiosair.dylib")` → `rwa_air_*` (AIR→NIR→Bifrost v7 in `tools/mesa/air/air_bifrost.c`); registers compiled Bifrost binaries → AIR bitcode/entry (`nm_air_m2b_lookup_binary`) for the M3 Mali compute backend in `port/nm_v2_bringup_stub.c`; Adreno-specific regids set invalid; linked/stitched functions and disk cache still stubbed |

## Local patches to `objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm`

Full diff: `port/upstream.patch`. All changes are gated or minimal:

1. **iOS 16.5 compile fix**: forward-declare `NMV2CommandBuffer (HAKIOSNMV2ResidencyForward) -useResidencySet:` before `NMV2CommandQueue` uses it (upstream compiles against an SDK that already knows the method).
2. **HakiOS device-shown gate** (`HAKIOS_NATIVE_METAL_PORT`):
   - include `hakios_metal_shown.h`;
   - bypass the upstream sibling `NativeAdrenoMetal.publish` marker check (HakiOS already gates publishing through boot-arg `metal=N` and `hakios_metal_shown()`);
   - in `-initWithAcceleratorPort:`, after the port/marker check, return nil unless `hakios_metal_shown(NULL)` says this process may see the device (`metal=1` → `metal_test` only, `metal=2/3/4` and `HakiosMetal.clients` as in the other HakiOS plugins).
3. No change to the Metal object graph / command encoding behavior.

## M1 build wiring (`userland/build.sh METAL=native`)

The frontend is compiled for `arm64` with the iPhoneOS 16.5 SDK and `-fobjc-arc`:

- `-DNM_V2_NO_AIR_COMPILER=1` — M1 only (removed in M2a; the AIR headers are now present so `NM_V2_HAS_AIR_COMPILER=1` / `NM_V2_HAS_AIR_CACHE=1`).
- M2a links `cpp/air-to-nir/src/mtlb_parser.cpp` + `port/nm_air_m2_bridge.cpp` (compiled as plain C++20) into `HakiosMetal`; `native-metal/port/NativeMetalIOS165Compat.h` adds `MTLDataTypeBFloat*` (121..124) and `MTLLanguageVersion3_1/3_2/4_0`.
- `-DNativeAdrenoMetalDevice=HakiosMetalDevice` — keeps the existing `HakiosMetal.plist` (`NSPrincipalClass = HakiosMetalDevice`) and the kernel's `MetalPluginClassName = HakiosMetalDevice` unchanged.
- `-include native-metal/port/NativeMetalIOS165Compat.h` — Metal 3.1+ type/protocol shims missing from the 16.5 SDK (`MTLResidencySet`, `MTLAllocation`, `MTLBindingAccess`, `MTLFunctionReflection`, sparse tiers, `MTLShaderValidation`, `MTLAttributeStrideStatic`, `MTLResidencySetDescriptor`). `port/NativeMetalIOS165Compat.mm` defines the two missing runtime classes.
- `port/nm_v2_bringup_stub.c` — generated fake FFI backend (device/resource/batch minimal success, `[nm-m1]` logs on device/alloc/commit). **M1 bring-up only**; replace with the real Rust+C++ Mali backend later.
- `port/nm_a740_bringup_stub.c` — minimal definitions for the 13 `nm_a740_*`/`nm_pm4_a740_*` symbols referenced by the frontend (descriptor/layout/statistics stubs; no textures in M1).
- `src/hakios_metal_shown.c` — existing visibility rules (`metal=N`, `HakiosMetal.clients`, `camtl=0` for window server).
- `userland/src/native_metal_probe.m` — M1 test-only UIKit dylib (`obj/libhakios.metalprobe.dylib`), injected into `Preferences` via `/etc/inject.conf` in the gl1013 test image. On load it calls `setprogname("metal_test")`, waits for an active `UIWindowScene`, and presents buttons for device / buffer / blit / library tests. Not part of the final product; remove with the fake backend once M1 bring-up is over.

## Regenerate the fake FFI stub

```sh
python3 native-metal/port/tools/gen_bringup_stub.py
```

It reads `objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h` and writes `port/nm_v2_bringup_stub.c` (manual special bodies are embedded in the generator).

## Upstream sync

Re-import the same paths from a newer upstream commit, re-apply the three minimal changes, regenerate `port/upstream.patch`, and check whether the iOS 16.5 compat shims or the FFI stub need updating. Never drop the upstream `LICENSE`/SPDX headers.
