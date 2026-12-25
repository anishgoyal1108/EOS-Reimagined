# FLTK upstream record

- Upstream: https://github.com/fltk/fltk
- Release: 1.4.5 (`release-1.4.5`)
- Source archive: https://github.com/fltk/fltk/archive/refs/tags/release-1.4.5.tar.gz
- SHA-256: `7715e69ce081fa9ce6da48bb0dd3b07a4cf2cf937813814c04272f36fff593ea`
- License: FLTK License (LGPL 2.0 with the static-linking exception), in `COPYING`

The source tree is the release archive with its top-level directory stripped, and with one local
change. `FL/math.h` defines `rint` and `copysign` only for Visual Studio before 2013, because newer
versions have them and may refuse a second definition. The line is upstream's own, from commit
`a4b9c2975a2d67435300e3f96a02c751dc458a04` of `branch-1.4`.

CMake disables shared libraries, tools, examples, tests, documentation, OpenGL, SVG, Wayland, and
print support for the manager build. FLTK links only into the manager executable.
