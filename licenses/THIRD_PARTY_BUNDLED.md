# Third-party libraries in the Linux onefile

The x86-64 package includes the notices below, the exact build's package
copyright files under `licenses/linux-runtime/`, and
`linux-onefile-inventory.json`. See
[the Linux inventory recipe](../build/ONEFILE_DEPENDENCIES.md) for the collection
and staging rules. Windows has a [separate inventory](../build/WINDOWS_FROZEN_DEPENDENCIES.md).

| Component | Notice text and release status |
|---|---|
| **CPython** | [PSF terms](PSF-Python.txt) and the installed CPython 3.12.11 `LICENSE.txt` from the build image (`licenses/linux-runtime/CPython-3.12.11-LICENSE.txt`). The release also ships the [incorporated-software notices](CPython-3.12.10-Incorporated-Software.txt), including the libmpdec notice. |
| **Tcl/Tk** | Tcl 8.6.11 and Tk 8.6.11 from Debian 11: the exact package copyright files `libtcl8.6_8.6.11+dfsg-1.copyright` and `libtk8.6_8.6.11-2.copyright` under `licenses/linux-runtime/`. |
| **FreeType** | [FreeType License](FTL-FreeType.txt) (the FTL option) and the Debian `libfreetype6_2.10.4+dfsg-1+deb11u2.copyright` copyright file under `licenses/linux-runtime/`. FreeType 2.10.4. |
| **PyUSB** | [BSD-3-Clause](BSD-3-Clause-pyusb.txt) for the universal 1.3.1 wheel. |
| **PyCryptodome** | [Base licence](pycryptodome-LICENSE.txt), [native notices](PyCryptodome-3.23.0-Native-NOTICES.txt), [LibTomCrypt](PyCryptodome-3.23.0-libtom-LICENSE.txt) and [SipHash](CC0-1.0-SipHash.txt). The Linux wheel (3.23.0, manylinux2014) carries the same native modules and a `LICENSE.rst` identical to the base licence. |
| **PyInstaller, certifi, platformdirs** | [PyInstaller COPYING](PyInstaller-COPYING.txt), [certifi notice](MPL-2.0-certifi.txt) and [MPL text](MPL-2.0.txt), [platformdirs MIT terms](MIT-platformdirs.txt). |
| **libusb and libudev** | Dynamic copies are excluded. The static usbboot embeds libusb and ships with the [LGPL licence](LGPL-2.1-libusb.txt) and [source and relink materials](../corresponding-source/README.md). |

The 1.3.0 onefile also bundles these system libraries from Debian 11: Tcl 8.6.11, Tk 8.6.11, FreeType 2.10.4, fontconfig, libpng, brotli, OpenSSL 1.1.1w, expat, libffi, bzip2, xz (liblzma), zlib, libuuid, libbsd, libmd and the X11 client libraries libX11, libXau, libXdmcp, libXext, libXft, libXrender and libXss. Each package's exact copyright file is under `licenses/linux-runtime/`. `linux-onefile-inventory.json` lists the bundled shared objects and records hashes for selected embedded inputs. libcap is not bundled. The reference copyright texts in [bundled/](bundled/) came from earlier inventory work; the build-generated files are the ones that apply.
