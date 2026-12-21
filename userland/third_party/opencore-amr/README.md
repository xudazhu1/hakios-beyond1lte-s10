# opencore-amr (AMR-NB) for voicd

`libopencore-amrnb.a` is the AMR-NB encoder/decoder static library built for iOS 16.5 / arm64 (Mach-O)
from **opencore-amr 0.1.5** (Apache License 2.0, see `LICENSE`), the OpenCORE AMR implementation used by
Android and Linphone. Source: Debian `opencore-amr_0.1.5.orig.tar.gz`, which mirrors
<https://github.com/BelledonneCommunications/opencore-amr>.

Build (WSL, same toolchain as `userland/build.sh`):

```
source xnu-env.sh
CC=xnu-clang CXX=xnu-clang AR=llvm-ar RANLIB=llvm-ranlib \
 CFLAGS="-arch arm64 -isysroot $THEOS/sdks/iPhoneOS16.5.sdk -O2 -w" \
 CXXFLAGS="-arch arm64 -isysroot $THEOS/sdks/iPhoneOS16.5.sdk -O2 -w -fno-exceptions -fno-rtti" \
 LDFLAGS="-arch arm64 -isysroot $THEOS/sdks/iPhoneOS16.5.sdk" \
 ./configure --host=aarch64-apple-darwin --enable-static --disable-shared --disable-dependency-tracking
make -j8 -C amrnb
```

Only the AMR-NB library and the two interface headers (`interf_enc.h`, `interf_dec.h`) are carried here;
`voicd.c` uses `Encoder_Interface_Encode` / `Decoder_Interface_Decode` with RFC 4867 octet-aligned
payloads (payload type 98, mode 7 / 12.2 kbps).
