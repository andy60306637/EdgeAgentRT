SUMMARY = "LLM inference in C/C++ (llama.cpp) with CUDA for Jetson Orin (sm_87)"
HOMEPAGE = "https://github.com/ggml-org/llama.cpp"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://LICENSE;md5=223b26b3c1143120c87e2b13111d3e99"

# Pinned upstream tag b12843. Bump deliberately and record the reason in
# docs/experiments (model results are only comparable at a fixed commit).
SRC_URI = "git://github.com/ggml-org/llama.cpp.git;protocol=https;branch=master"
SRCREV = "918fe468dbaae80bcdaf975c1b368023f2578ead"
PV = "0.0.12843"

S = "${WORKDIR}/git"

inherit cmake cuda pkgconfig

DEPENDS += "libcublas"
# ggml-cuda.cu includes <nvml.h> unconditionally but resolves NVML with dlopen at
# runtime (no link). Jetson has no libnvidia-ml, so the lookup fails and ggml
# falls back cleanly; only the header is needed at build time.
DEPENDS += "cuda-nvml"

# Orin (Ampere, compute capability 8.7). Consumed by cuda.bbclass.
CUDA_ARCHITECTURES = "87"

# Cortex-A78AE: Armv8.2-A + dotprod + fp16. GGML_NATIVE must be OFF when cross-compiling.
# Build-time network access is forbidden in Yocto, and the runtime is local-only (ADR-05):
# no OpenSSL/HTTPS client, no web UI download, no prebuilt binaries.
EXTRA_OECMAKE = " \
    -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=ON \
    -DGGML_NATIVE=OFF \
    -DGGML_CPU_ARM_ARCH=armv8.2-a+dotprod+fp16 \
    -DGGML_CUDA=ON \
    -DLLAMA_OPENSSL=OFF \
    -DLLAMA_BUILD_UI=OFF \
    -DLLAMA_USE_PREBUILT_UI=OFF \
    -DLLAMA_CONNECT=OFF \
    -DLLAMA_BUILD_TESTS=OFF \
    -DLLAMA_BUILD_EXAMPLES=OFF \
    -DLLAMA_BUILD_TOOLS=ON \
    -DLLAMA_BUILD_SERVER=ON \
    -DLLAMA_TOOLS_INSTALL=ON \
"

# llama.cpp installs unversioned shared libraries (libllama.so, libggml*.so).
# Ship them in the main package instead of -dev.
FILES_SOLIBSDEV = ""
FILES:${PN} += "${libdir}/*.so"
INSANE_SKIP:${PN} += "dev-so"

# llama-server, llama-cli, llama-bench etc. land in ${bindir}.
RDEPENDS:${PN} += "libcublas"

# NOTE(M1): first build of this recipe is unverified. Expected trouble spots:
#  - CMake CUDA detection (tegra-cmake-overrides handles FindCUDAToolkit)
#  - new upstream options at a later tag; re-check option() names when bumping SRCREV
#  - binary size: check do_package output against the rootfs budget
