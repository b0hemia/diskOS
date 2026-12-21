# Linux onefile dependency inventory

The x86-64 release recipe freezes the GUI and CLI together. It uses the
official Python 3.12.11 Debian 11 image index pinned in
[`build-linux-onefile.sh`](build-linux-onefile.sh) and selects `linux/amd64`. Debian 11 gives the
[glibc 2.31 floor](https://packages.debian.org/bullseye/libs/libc6).
The build uses the locked Linux and universal wheels in
[`linux-build.lock`](linux-build.lock). For PyInstaller and PyCryptodome the
hashes identify the x86-64 wheels in the upstream release file lists.
[PyInstaller 6.16.0](https://pypi.org/project/pyinstaller/6.16.0/) ·
[PyCryptodome 3.23.0](https://pypi.org/project/pycryptodome/3.23.0/)

Prepare the tools with `build/build-squashfs-static.sh` and
`build/build-usbboot-pinned.sh`. From `vendor/linux-x86_64/`, record the
qualified outputs with `sha256sum usbboot mksquashfs unsquashfs` and commit
those lines as `build/linux-native.sha256`. Keep the tools and usbboot
manifest under `vendor/linux-x86_64/`. Run
`build/build-linux-onefile.sh --wheelhouse DIRECTORY` from the release revision.
For staging, set `DISKOS_LINUX_PYTHON` to the Python executable in a maintainer
environment with PyInstaller 6.16.0 installed from the locked wheelhouse.

`dist/linux-onefile-inventory.json` lists the shared objects in the finished
PyInstaller CArchive, including aliases, by archive path. ELF entries record
their SHA-256 and notice filename, with the project PyCryptodome notices used
for the wheel's native modules. The inventory also records the executable hash,
source revision, bundled native tool and payload hashes, and generated notice
hashes. Staging verifies these against the release inputs and puts the generated
notices under `licenses/linux-runtime/`.
[PyInstaller archive inspection](https://pyinstaller.org/en/stable/advanced-topics.html)

| Component | Recipe and notice |
|---|---|
| **CPython** | The spec collects CPython and its extensions. The recipe copies the installed 3.12.11 `LICENSE.txt` and stages the repo's [PSF text](../licenses/PSF-Python.txt). The 1.3.0 build ships it as `licenses/linux-runtime/CPython-3.12.11-LICENSE.txt`. |
| **Tcl/Tk** | The build requires Tcl/Tk libraries, `_tkinter` and startup scripts. The generated notices carry the Debian package versions and copyright files. The 1.3.0 build collects Tcl/Tk 8.6.11 (`libtcl8.6_8.6.11+dfsg-1.copyright`, `libtk8.6_8.6.11-2.copyright`). |
| **FreeType** | For a collected `libfreetype.so`, use the FTL option. Stage [FTL-FreeType.txt](../licenses/FTL-FreeType.txt) and the exact Debian package copyright file with attribution. The 1.3.0 build collects FreeType 2.10.4 (`libfreetype6_2.10.4+dfsg-1+deb11u2.copyright`). |
| **libcap** | If collected, carry the exact Debian copyright file and apply the BSD terms to code offered under those terms. The 1.3.0 build does not collect `libcap.so`. |
| **PyCryptodome 3.23.0** | The spec collects native AES modules and excludes SelfTest imports. Stage the [base licence](../licenses/pycryptodome-LICENSE.txt), [native notices](../licenses/PyCryptodome-3.23.0-Native-NOTICES.txt), LibTomCrypt dedication and CC0 SipHash text. The 1.3.0 Linux wheel carries the same native modules, and its `LICENSE.rst` is identical to the staged base licence. |
| **PyUSB 1.3.1** | The spec imports PyUSB and the libusb backend. The Linux lock uses the same universal wheel as the Windows lock. Stage [BSD-3-Clause-pyusb.txt](../licenses/BSD-3-Clause-pyusb.txt). |
| **libudev and dynamic libusb** | Excluded from Analysis and rejected by the archive inventory. Device detection uses host libusb. The static `usbboot` contains libusb 1.0.27 and uses its existing source and relink route, with [LGPL-2.1-libusb.txt](../licenses/LGPL-2.1-libusb.txt) alongside it. |
| **PyInstaller, certifi, platformdirs** | Stage [PyInstaller's COPYING](../licenses/PyInstaller-COPYING.txt), [certifi's notice](../licenses/MPL-2.0-certifi.txt) and the [platformdirs licence](../licenses/MIT-platformdirs.txt). |

The 1.3.0 build was inventoried: besides the components above it collects Tcl 8.6.11, Tk 8.6.11, FreeType 2.10.4, fontconfig, libpng, brotli, OpenSSL 1.1.1w, expat, libffi, bzip2, xz (liblzma), zlib, libuuid, libbsd, libmd and the X11 client libraries libX11, libXau, libXdmcp, libXext, libXft, libXrender and libXss from Debian 11. `linux-onefile-inventory.json` lists the bundled shared objects and records hashes for selected embedded inputs. The exact Debian package copyright files are staged under `licenses/linux-runtime/`. Check the inventory again whenever the build image or the wheel lock changes.

See [NOTICE.md](../NOTICE.md) for the static Linux flash tools and
[THIRD_PARTY_BUNDLED.md](../licenses/THIRD_PARTY_BUNDLED.md) for the notice index.
