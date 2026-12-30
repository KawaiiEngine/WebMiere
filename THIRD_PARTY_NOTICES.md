# Third-Party Notices

This file summarizes factual third-party licensing and distribution information for WebMiere. It is not legal advice, and the applicable upstream license terms remain controlling.

## WebMiere Licensing Scope

- Publisher: KawaiiEngine
- Copyright: Copyright (c) 2026 KawaiiEngine (Sashimiso)
- Source files under `src/`: Mozilla Public License 2.0
- Installed source license text: `assets\licenses\WebMiere-MPL-2.0.txt`
- Corresponding source for this release: https://github.com/KawaiiEngine/WebMiere/releases/
- Official prebuilt binaries and the installer are distributed under separate terms. Those terms do not limit the rights granted under the MPL-2.0 to the source files under `src/`.
- The installer, artwork, characters, logos, branding, and other materials are not licensed under the MPL unless expressly stated.

## Adobe Premiere Pro C++ SDK

- Adobe Premiere Pro 26.0 C++ SDK is a build-time dependency.
- Adobe SDK headers, samples, documentation, libraries, and binaries are not vendored or redistributed by this repository.
- Developers must obtain the SDK separately under Adobe's terms.

## FFmpeg

WebMiere dynamically links to the current KawaiiEngine shared FFmpeg build.

- FFmpeg version: 8.1.2
- FFmpeg commit: `38b88335f99e76ed89ff3c93f877fdefce736c13`
- Build identity: `n8.1.2-kawaiiengine-webmiere-aac`
- License reported by the runtime: `LGPL version 3 or later`
- Linkage: dynamic/shared DLL linkage
- KawaiiEngine modified FFmpeg on 2026-12-28 to add optional timestamp-based PNS initialization for AAC-LC decoding. The `webmiere_pns_pts` option is disabled by default and enabled by WebMiere for AAC-LC.
- Installed license texts: `assets\licenses\FFmpeg-COPYING.LGPLv3.txt` and `assets\licenses\FFmpeg-COPYING.GPLv3.txt`

Runtime contains exactly:

```text
avcodec-62.dll
avformat-62.dll
avutil-60.dll
swscale-9.dll
swresample-6.dll
```

The exact FFmpeg source archives, build information, configuration records, license records, source-change diff, SHA-256 manifests, and build instructions are included at `assets\licenses\source\FFmpeg-WebMiere-8.1.2-5-Corresponding-Source.zip`.

WebMiere requires a supported NVIDIA GPU. AV1 requires NVIDIA hardware decoding support. CPU fallback uses libdav1d for AV1 and the native FFmpeg decoder for VP9.

## dav1d

- Version: 1.5.1
- Commit: `42b2b24fb8819f1ed3643aa9cf2a62f03868e3aa`
- License: BSD 2-Clause
- Linkage: the static dav1d library is linked into FFmpeg `avcodec-62.dll`.
- No separate `dav1d.dll` or `libdav1d.dll` is shipped.
- Installed license text: `assets\licenses\dav1d-COPYING.BSD-2-Clause.txt`, copied from the exact pinned upstream `COPYING`.
- The exact corresponding dav1d source archive and build records are included in `assets\licenses\source\FFmpeg-WebMiere-8.1.2-5-Corresponding-Source.zip`.

## nv-codec-headers

- Version: 13.0.19.0
- Commit: `e844e5b26f46bb77479f063029595293aa8f812d`
- Used to build FFmpeg NVDEC support.
- The source archive is included in `assets\licenses\source\FFmpeg-WebMiere-8.1.2-5-Corresponding-Source.zip` with the FFmpeg source material.
- Installed license notices: `assets\licenses\nv-codec-headers-MIT.txt`, extracted verbatim from the pinned source headers.
- The headers carry complete MIT-style copyright, permission, and disclaimer notices in the pinned source archive.

## NVIDIA CUDA and NPP

- WebMiere uses CUDA Runtime and NVIDIA Performance Primitives.
- Only runtime DLLs required by the final WebMiere binary may be redistributed.
- The complete CUDA Toolkit, compilers, headers, development tools, and import libraries must not be included in the end-user package.
- Installed license text: `assets\licenses\NVIDIA-CUDA-Toolkit-12.9-EULA.txt`, copied from the CUDA Toolkit 12.9 EULA used for this build.
- The final CUDA/NPP runtime DLL allowlist for this release is:

```text
cudart64_12.dll
nppc64_12.dll
nppicc64_12.dll
nppidei64_12.dll
nppig64_12.dll
```

- `nppc64_12.dll` is not a direct delay-load dependency of `WebMiere.prm`, but it is required by the shipped NPP runtime set and is preloaded with the other NVIDIA runtime DLLs.
- `nvcuda.dll` is supplied by the installed NVIDIA graphics driver and must not be bundled.

## Microsoft Runtime

- WebMiere uses the MSVC `/MD` runtime model.
- Microsoft Visual C++ 2015-2022 Redistributable x64 may be required.
- The installer may bundle `VC_redist.x64.exe` as a prerequisite payload and run it during installation.
- `VC_redist.x64.exe` is not installed into the final WebMiere plugin directory.
- Redistribution must follow Microsoft's applicable terms.
- Installed acquisition note: `assets\licenses\Microsoft-Visual-Cpp-Redistributable.txt`

## Installer

- The WebMiere setup executable is built with Inno Setup; see the Inno Setup project for its license terms.

## Installer and Brand Assets

- Mina and Miere are original WebMiere characters belonging to
  KawaiiEngine (Sashimiso).
- WebMiere logos, icons, installer artwork, promotional images,
  and character assets are proprietary and all rights are reserved.
- Their use is governed by `ARTWORK_POLICY.md`.
- Non-commercial fan art is welcome under that policy.
- No third-party artwork or icons are included unless explicitly
  identified in this notice.
