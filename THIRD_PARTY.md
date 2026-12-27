# Third-party material

The runtime and translation tools derive from [Andr995/SpartanRecomp-Win-](https://github.com/Andr995/SpartanRecomp-Win-) and [ze-castro/spartan-total-warrior-recomp](https://github.com/ze-castro/spartan-total-warrior-recomp). The user supplies the disc. See [LICENSE](LICENSE) for the scope of the Unlicense.

| Item | Where | License | How it is used |
| --- | --- | --- | --- |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS/tree/9981c6350dc58c0ce21f024fd65e31e851c31689) | Optional Windows build, `stw_ngx.dll`, `nvngx_dlss.dll` and `nvngx_dlssd.dll` | [NVIDIA RTX SDKs license](https://github.com/NVIDIA/DLSS/blob/9981c6350dc58c0ce21f024fd65e31e851c31689/LICENSE.txt), local copy `build/LICENSE-NVIDIA.txt` | DLSS Super Resolution and Ray Reconstruction. This software contains source code provided by NVIDIA Corporation. |
| [MinGW-w64 Direct3D 12 declarations](https://github.com/mingw-w64/mingw-w64/tree/master/mingw-w64-headers/include) | `tools/dxr/include/d3d12.h` and corresponding `d3d12.idl` | IDL copyright 2016 Józef Kucia for CodeWeavers, LGPL 2.1 or later. See `tools/dxr/COPYING.LGPL` | Build-time declarations for SDKs missing the DXR 1.1 interfaces |
| Xbox kernel export list (`xboxkrnl.def`) | `runtime/data/xboxkrnl.def` | CC0-1.0 per file header, Stefan Schmidt (nxdk) | ordinal-to-name table for kernel calls |
| [XbSymbolDatabase](https://github.com/Cxbx-Reloaded/XbSymbolDatabase/tree/e0034721ef1bcb683917f70ccbce9d2a80ccc9ae) OOVPA signatures | Fetched locally by `scripts/fetch_oovpa.ps1` or `scripts/launcher-tools.ps1` | See the [upstream license](https://github.com/Cxbx-Reloaded/XbSymbolDatabase/blob/e0034721ef1bcb683917f70ccbce9d2a80ccc9ae/LICENSE) | Recognise statically linked Direct3D, DirectSound and XAPI functions |
| [Python embeddable distribution](https://www.python.org/ftp/python/3.13.12/) | RecompLauncher setup, local cache | PSF License | Private Python 3.13.12 interpreter |
| [LLVM-MinGW](https://github.com/mstorsjo/llvm-mingw/releases/tag/20261215) | RecompLauncher setup, local cache if x64 MinGW GCC is absent | LLVM and bundled component licenses in the upstream distribution | Native Windows compiler and linker |
| [Capstone](https://pypi.org/project/capstone/5.0.9/) | Python package installed locally or extracted to the RecompLauncher tool cache | BSD-3-Clause | disassembler for the function finder and the lifter |
| Unicorn | Python package, dev-time (`tools/difftest.py` only) | GPL-2.0 | reference emulator used to test the lifter; not linked into the game |
| xemu, Cxbx-Reloaded, nxdk and public NV2A documentation | none copied | various | consulted as references for how the original Xbox GPU, kernel and libraries behave |

If you redistribute anything built from this project, note that the generated translation (`build/lifted.c`, `analysis/`) is derived from the
game's copyrighted executable and must not be published.
