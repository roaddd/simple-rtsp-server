# GoogleTest source package

- Version: release-1.11.0 (compatible with the project's older MinGW compiler)
- Upstream: https://github.com/google/googletest
- Commit: `e2239ee6043f73722e7aa812a459f54a28552929`
- Archive SHA256: `9f04e6f97a08d1b54a17f8042d0e2e42921cbdd4a98bf1388b8f56b3dd12ee9c`
- License: BSD-3-Clause, see [LICENSE](LICENSE), also included in the archive.

The archive was generated from the unmodified upstream release checkout:

```sh
git archive --format=tar.gz --prefix=googletest-1.11.0/ \
  --output=googletest-1.11.0.tar.gz release-1.11.0
```

This is a source snapshot generated with `git archive`, rather than a byte-for-byte
copy of GitHub's downloadable tarball. The checksum above identifies this package.

`BUILD_TESTING=ON` verifies and extracts it under the build directory, then
compiles it using the same compiler/toolchain as the tests. No network access or
preinstalled GoogleTest is required. The source tree is never used as an extraction
destination. Only test executables link GoogleTest; the RTSP library does not.
