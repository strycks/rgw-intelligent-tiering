# RGW Intelligent Tiering

Automatic storage tiering for Ceph Object Gateway (RGW), in C++. It counts object accesses, keeps
a decaying score per object, and moves each object between storage classes through RGW's own
transition path.

**Status:** early development against Ceph v21.2.2. This is a rewrite of the
[original Go version](https://github.com/strycks/rgw-intelligent-tiering-go).

Not affiliated with or endorsed by the Ceph project.

## Building

Needs GCC 13, CMake 3.28, Ninja and GoogleTest (Ubuntu 24.04 packages work). The core library does
not need Ceph.

```sh
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
```

## License

LGPL-2.1-or-later, see [LICENSE](LICENSE).
