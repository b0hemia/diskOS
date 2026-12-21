# macOS arm64 native-tool corresponding source

`vendor/setup-macos.sh` builds the native tools and libraries from these archives
and checks every archive and patch against the SHA-256 pins below. The retained
`homebrew-formulas/` snapshots document the previous build recipe.

| File | Component | Version | License | SHA-256 |
|---|---|---|---|---|
| `squashfs-tools-4.7.5.tar.gz` | mksquashfs, unsquashfs | 4.7.5 | GPL-2.0-or-later | `547b7b7f4d2e44bf91b6fc554664850c69563701deab9fd9cd7e21f694c88ea6` |
| `squashfs-tools-4.7.5-f88f4a65.patch` | Darwin build patch | f88f4a65 | GPL-2.0-or-later (upstream patch) | `3f3f568514c57fd50f508fef67e0e293a9668067801f42d4471b429a79bd1575` |
| `lzo-2.10.tar.gz` | liblzo2.2.dylib | 2.10 | GPL-2.0-or-later | `c0f892943208266f9b6543b3ae308fab6284c5c90e627931446fb49b4221a072` |
| `libusb-1.0.30.tar.bz2` | libusb-1.0.0.dylib | 1.0.30 | LGPL-2.1-or-later | `fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf` |
| `lz4-1.10.0.tar.gz` | liblz4.1.10.0.dylib | 1.10.0 | BSD-2-Clause (library) | `537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b` |
| `xz-5.8.4.tar.gz` | liblzma.5.dylib | 5.8.4 | 0BSD (liblzma); GPL-2.0-or-later parts in source | `0014c7886930454fe8bd4228665b51af55eeae560ea135c9c4cd33f55b2591d9` |
| `zstd-1.5.7.tar.gz` | libzstd.1.5.7.dylib | 1.5.7 | BSD-3-Clause or GPL-2.0-only (library); MIT/BSD-2-Clause parts in source | `37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3` |

With Xcode Command Line Tools installed, run `bash vendor/setup-macos.sh` from
the root of the extracted release or checkout. This rebuilds the tools for the
current architecture with a macOS 11.0 deployment target. The recipe
applies the Darwin patch before building `mksquashfs` and `unsquashfs` with LZO
support. It configures libusb with `ac_cv_func_pipe2=no` and builds `usbboot`
from `src/usbboot/usbboot.c` against that library. It bundles the five dylibs
under `lib/` and uses `install_name_tool` to rewrite their references to
`@loader_path/lib/` from executables and `@loader_path/` from dylibs.

libusb is LGPL-2.1-or-later. Its source archive is listed above and its license
is in `licenses/LGPL-2.1-libusb.txt`.

To relink `usbboot` with your modified libusb, work in a local copy of the
sources. Unpack `libusb-1.0.30.tar.bz2`, edit the library, and repack it under
the same archive name with the `libusb-1.0.30/` top-level directory. Run
`shasum -a 256 corresponding-source/macos-arm64/libusb-1.0.30.tar.bz2` from the
source root and replace the libusb SHA-256 pin in your local copy of
`vendor/setup-macos.sh` with that digest. Rerun `bash vendor/setup-macos.sh` to
build and link `vendor/macos-<arch>/usbboot` against your modified library.
Keep the rebuilt `usbboot` with its adjacent `lib/` directory.
