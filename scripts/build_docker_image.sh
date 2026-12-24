#!/bin/bash

# =============================================================================
# build_docker_image.sh - Build the Mooncake runtime Docker image (sf profile)
#
# Builds docker/mooncake.Dockerfile (multi-stage, BuildKit) and tags the
# resulting image as mooncake:<git-describe>-<pyShort>-<cuShort>, e.g.
#   v0.3.14-623-gabcdef01-py311-cu130
# The wheel inside the image is stamped with the same git-describe info via
# MOONCAKE_WHEEL_VERSION_SUFFIX (see scripts/build_wheel.sh), yielding a PEP
# 440 local version like 0.3.14+0.3.14.623.gabcdef01.
#
# This wrapper applies the SiliconFlow build profile on top of the upstream
# dockerfile (all defaults overridable via env):
#   - CUDA base images from an internal registry mirror (CUDA_IMAGE_PREFIX),
#     required on networks where docker.io is unreachable.
#   - BUILD_WITH_EP=0: store / TransferEngine image without the torch/EP/PG
#     stack (smaller builder and runtime images).
#   - USE_TENT=1: ship the TENT runtime in the wheel/image (still opt-in at
#     runtime via MC_USE_TENT=1); needed by crossing.
#   - PyPI / Go module mirrors for restricted networks.
#
# Usage:
#   ./scripts/build_docker_image.sh
#   CUDA_VERSION=13.2.0 PYTHON_VERSION=3.11 ./scripts/build_docker_image.sh
#   BUILD_WITH_EP=1 ./scripts/build_docker_image.sh   # torch+EP+PG profile
#
# Env vars (all optional, shown with defaults):
#   CUDA_VERSION         13.2.0     CUDA toolkit base tag.
#   UBUNTU_VERSION       22.04      Ubuntu base.
#   PYTHON_VERSION       3.11       Installed via deadsnakes PPA (major.minor).
#   BUILD_WITH_EP        0          1 = torch + -DWITH_EP=ON + PG prebuild.
#   USE_TENT             1          1 = build TENT into the wheel/image.
#   TORCH_VERSION        2.14.1     Torch version (BUILD_WITH_EP=1 only).
#   TORCH_CUDA_ARCH_LIST "8.0;9.0;10.3"
#                                    Torch arch list (BUILD_WITH_EP=1 only).
#   BUILD_JOBS           8          Ninja/pip parallelism bound.
#   CUDA_IMAGE_PREFIX    dk.sc4.ai:10443/
#                                   Registry mirror prefix for the CUDA base
#                                   images. Set CUDA_IMAGE_PREFIX="" for the
#                                   public nvidia/cuda images.
#   PIP_INDEX_URL        https://pypi.tuna.tsinghua.edu.cn/simple
#                                   PyPI index for every pip call in the build.
#   GO_PROXY             https://goproxy.cn,direct
#                                   Go module proxy ("" = Go default).
#   GO_SUMDB             sum.golang.google.cn
#                                   Go checksum DB ("" = Go default).
#   GH_MIRROR            ""         Prefix for GitHub archive fetches used by
#                                   the pybind11/boost/YLT dep stages.
#   IMAGE_NAME           mooncake   Repository name for the produced image.
#   DOCKERFILE           docker/mooncake.Dockerfile
#   BUILDKIT             1          Set to 0 to disable BuildKit.
#   SKIP_SMOKE_TEST      0          1 = skip the post-build import smoke test.
#
# Prerequisites:
#   - The pybind11 submodule commit is passed to the build via the submodule
#     gitlink (`git rev-parse HEAD:extern/pybind11`), so the submodule does
#     NOT need to be populated on the host.
#   - The CUDA base images must be pullable (directly or via CUDA_IMAGE_PREFIX).
# =============================================================================

set -e
set -o pipefail

# Resolve repo root so the script can be run from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

# ---- Build args (env-overridable) -------------------------------------------
CUDA_VERSION="${CUDA_VERSION:-13.2.0}"
UBUNTU_VERSION="${UBUNTU_VERSION:-22.04}"
PYTHON_VERSION="${PYTHON_VERSION:-3.11}"
BUILD_WITH_EP="${BUILD_WITH_EP:-0}"
USE_TENT="${USE_TENT:-1}"
TORCH_VERSION="${TORCH_VERSION:-2.14.1}"
TORCH_CUDA_ARCH_LIST="${TORCH_CUDA_ARCH_LIST:-8.0;9.0;10.3}"
BUILD_JOBS="${BUILD_JOBS:-8}"
CUDA_IMAGE_PREFIX="${CUDA_IMAGE_PREFIX:-dk.sc4.ai:10443/}"
PIP_INDEX_URL="${PIP_INDEX_URL:-https://pypi.tuna.tsinghua.edu.cn/simple}"
GO_PROXY="${GO_PROXY:-https://goproxy.cn,direct}"
GO_SUMDB="${GO_SUMDB:-sum.golang.google.cn}"
GH_MIRROR="${GH_MIRROR:-}"
IMAGE_NAME="${IMAGE_NAME:-mooncake}"
DOCKERFILE="${DOCKERFILE:-docker/mooncake.Dockerfile}"
BUILDKIT="${BUILDKIT:-1}"
SKIP_SMOKE_TEST="${SKIP_SMOKE_TEST:-0}"

export DOCKER_BUILDKIT="${BUILDKIT}"

# ---- pybind11 submodule commit (gitlink; no host checkout required) --------
PYBIND11_COMMIT="$(git rev-parse HEAD:extern/pybind11)"

# ---- Compute image tag from git describe --tags ----------------------------
# Uses `git describe --tags --always --match 'v*'` (the match keeps npu-*
# release tags out) keeping the `v` prefix and `-` separators for readability
# and traceability, e.g. v0.3.14-623-gabcdef01.
# The wheel version is derived from the same source as a PEP 440 local
# version suffix (MOONCAKE_WHEEL_VERSION_SUFFIX, '-' replaced by '.').
GIT_DESCRIBE="$(git describe --tags --always --match 'v*' 2>/dev/null || git rev-parse --short HEAD)"
PY_SHORT="py$(echo ${PYTHON_VERSION} | tr -d .)"
CU_SHORT="cu$(echo ${CUDA_VERSION} | cut -d. -f1-2 | tr -d .)"
# The cuXXX segment is intentionally absent from the wheel version suffix:
# the wheel package name already encodes the CUDA variant
# (mooncake-transfer-engine-cuda13 for CUDA >= 13 builds).
WHEEL_VERSION_SUFFIX="$(echo "${GIT_DESCRIBE}" | sed 's/^v//; s/-/./g')"
IMAGE_TAG="${GIT_DESCRIBE}-${PY_SHORT}-${CU_SHORT}"
SHORT_COMMIT="$(git rev-parse --short HEAD)"

IMAGE_REF="${IMAGE_NAME}:${IMAGE_TAG}"

echo "=== Mooncake Docker image build (sf profile) ==="
echo "  repo:       ${REPO_ROOT}"
echo "  branch:     $(git branch --show-current 2>/dev/null || echo detached)"
echo "  commit:     ${SHORT_COMMIT}"
echo "  describe:   ${IMAGE_TAG}"
echo "  wheel ver:  +${WHEEL_VERSION_SUFFIX} (local version suffix)"
echo "  dockerfile: ${DOCKERFILE}"
echo "  build args: CUDA=${CUDA_VERSION} UBUNTU=${UBUNTU_VERSION} PYTHON=${PYTHON_VERSION}"
echo "              EP=${BUILD_WITH_EP} TENT=${USE_TENT} JOBS=${BUILD_JOBS} TORCH_ARCH=${TORCH_CUDA_ARCH_LIST}"
echo "  image:      ${IMAGE_REF}"
echo

docker build \
    --build-arg CUDA_VERSION="${CUDA_VERSION}" \
    --build-arg UBUNTU_VERSION="${UBUNTU_VERSION}" \
    --build-arg PYTHON_VERSION="${PYTHON_VERSION}" \
    --build-arg BUILD_WITH_EP="${BUILD_WITH_EP}" \
    --build-arg USE_TENT="${USE_TENT}" \
    --build-arg TORCH_VERSION="${TORCH_VERSION}" \
    --build-arg TORCH_CUDA_ARCH_LIST="${TORCH_CUDA_ARCH_LIST}" \
    --build-arg BUILD_JOBS="${BUILD_JOBS}" \
    --build-arg CUDA_IMAGE_PREFIX="${CUDA_IMAGE_PREFIX}" \
    --build-arg PIP_INDEX_URL="${PIP_INDEX_URL}" \
    --build-arg GO_PROXY="${GO_PROXY}" \
    --build-arg GO_SUMDB="${GO_SUMDB}" \
    --build-arg GH_MIRROR="${GH_MIRROR}" \
    --build-arg MOONCAKE_WHEEL_VERSION_SUFFIX="${WHEEL_VERSION_SUFFIX}" \
    --build-arg "PYBIND11_COMMIT=${PYBIND11_COMMIT}" \
    --build-arg http_proxy --build-arg https_proxy \
    --build-arg HTTP_PROXY --build-arg HTTPS_PROXY \
    --build-arg no_proxy --build-arg NO_PROXY \
    -t "${IMAGE_REF}" \
    -f "${DOCKERFILE}" \
    .

echo
echo "=== Build complete ==="
echo "Image: ${IMAGE_REF}"
echo "Size:  $(docker images "${IMAGE_REF}" --format '{{.Size}}')"

# Optional import smoke test (guarded so it doesn't mask a successful build).
if [ "${SKIP_SMOKE_TEST}" != "1" ]; then
    echo "=== Smoke test: import mooncake ==="
    # --gpus all is required: libcuda.so.1 is provided by the host NVIDIA
    # driver, not bundled in the CUDA runtime image.  The compat dir
    # LD_LIBRARY_PATH mirrors the CUDA major.minor from CUDA_VERSION.
    CUDA_COMPAT="/usr/local/cuda-${CUDA_VERSION%.*}"
    TENT_CHECK="print('mooncake.tent: NOT BUILT')"
    if [ "${USE_TENT}" = "1" ]; then
        TENT_CHECK="import mooncake.tent"
    fi
    if docker run --rm --gpus all --entrypoint /bin/bash "${IMAGE_REF}" -c "
            export LD_LIBRARY_PATH=${CUDA_COMPAT}/compat:\${LD_LIBRARY_PATH:-}
            /usr/bin/python -c 'import mooncake; from mooncake.engine import TransferEngine; from mooncake.store import MooncakeDistributedStore; ${TENT_CHECK}; print(\"import OK\")'
        "; then
        echo "Smoke test passed."
    else
        echo "WARNING: smoke test failed (image is still built)." >&2
    fi
fi
