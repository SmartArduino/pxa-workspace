# Linux DevKit native runtime builder

Maintainer-only layer over `deps/pxa-system/tools/release/Dockerfile`. Build that
base first and pass its inspected immutable image ID as `BASE_IMAGE`. Supply
`sdl2.tar.gz` and `curl.tar.gz` in the build context, with top-level `sdl2/` and
`curl/` directories. Compare input digests with `sources.json`; retain upstream
licenses. Release source archives are kept with the signed release assets, not
in this directory.

Build `Dockerfile` with `BASE_IMAGE` set to the inspected base ID, then build
`Dockerfile.archive` with `NATIVE_BASE_IMAGE` set to the inspected first image ID.
The second layer supplies a BSD libarchive with ACL/Nettle/LZO disabled and
OpenSSL enabled, preventing distro CMake from pulling copyleft dependencies.
Supply the exact `libarchive-source.tar.gz` from `sources.json` in its context.
Use the final image for all remaining steps. Configure the desktop simulator with
`CMAKE_PREFIX_PATH=/native`, `SDL2_DIR=/native/lib/cmake/SDL2`,
`CURL_NO_CURL_CMAKE=ON`,
`CURL_LIBRARY_RELEASE=/native/lib/libcurl.so`,
`CURL_LIBRARY_DEBUG=/native/lib/libcurl.so` and `CURL_INCLUDE_DIR=/native/include`.
The product workspace's `tools/release.py` reads the reviewed image ID from
`sources.json`, checks that it is installed locally, and uses these settings and
the runtime auditor automatically. It keeps native build directories separate
by release version while reusing compiler caches. Commit any reviewed builder
update and its inspected ID before preparing an official release.
Run the normal source license gate and CTest suite. Seed copies of
`/native/lib/libcurl.so.4` `/native/lib/libSDL2-2.0.so.0` and `/native/lib/libarchive.so.13` in a `native-runtime/`
subdirectory of the simulator build before assembly so distro CMake cannot pull
a different curl into the private dependency closure.

Mount this directory at `/release-runtime` and use `assemble_parallel.py` in
place of `assemble.py`, with the same arguments. It preserves the upstream tar
layout and signing scheme, verifies the actual ELF closure before archiving,
and includes the runtime inventory, recipe and upstream notices. The base PXA
source tree must remain clean and committed. Optional Python GPL bindings and
Pillow Raqm/TIFF/ImageQuant are excluded; normal PXA PNG/JPEG/WebP and FreeType
font tooling remain available. Native Linux audio requires PipeWire. X11 or
Wayland and the normal operating-system loader/glibc remain host requirements.
This does not permit arbitrary LGPL libraries in the shipped kit. Check CMake archive support with `cmake -E tar tf` on a
released SDK component in the clean offline consumer environment.

Verify the final archive in an offline, read-only container without the source
tree: build all four targets, run the simulator and install from its signed
split manifest. Keep test output and build logs under ignored `local/artifacts`.

## Preparing the 0.13.0 source archives

Export SDL2 from the pinned Git commit. Verify the original curl tarball against
`upstream_sha256` and its upstream signature before extracting it into an empty
`curl/` directory. Both build inputs must match `archive_sha256`. Keep the
upstream copyright and license files in each tree.

```sh
git -C sdl2 archive --format=tar.gz --prefix=sdl2/ HEAD > sdl2.tar.gz
mkdir curl
tar -xzf curl-8.23.0.tar.gz -C curl --strip-components=1
tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf - curl | gzip -n > curl.tar.gz
sha256sum sdl2.tar.gz curl.tar.gz libarchive-source.tar.gz
```
