#!/bin/bash

# =============================================================================
# build_wheel_and_upload.sh - Build the Mooncake wheel and upload it to OSS
#
# Builds only to the `wheel-export` stage of docker/mooncake.Dockerfile and
# streams the produced wheel straight to OUTPUT_DIR via BuildKit `--output`
# (no container is run), then uploads it to OSS under a per-build date dir.
#
# The wheel version is stamped with the git-describe info as a PEP 440 local
# version suffix (MOONCAKE_WHEEL_VERSION_SUFFIX, see
# scripts/build_docker_image.sh), so each build is identifiable by commit.
# The CUDA variant is not part of the suffix: the wheel package name already
# encodes it (mooncake-transfer-engine-cuda13 for CUDA >= 13 builds), so the
# OSS upload path doesn't repeat it either.
#
# Applies the same SiliconFlow build profile as build_docker_image.sh
# (registry/PyPI/Go mirrors, BUILD_WITH_EP=0, USE_TENT=1 defaults).
#
# Usage:
#   ./scripts/build_wheel_and_upload.sh
#   SKIP_UPLOAD=1 ./scripts/build_wheel_and_upload.sh    # build + extract only
#   PYTHON_VERSION=3.10 ./scripts/build_wheel_and_upload.sh
#
# Env vars (all optional; see build_docker_image.sh for the full profile):
#   CUDA_VERSION         13.2.0     CUDA toolkit base tag.
#   UBUNTU_VERSION       22.04      Ubuntu base.
#   PYTHON_VERSION       3.11       Installed via deadsnakes PPA (major.minor).
#   BUILD_WITH_EP        0          1 = torch + -DWITH_EP=ON (+PG prebuild).
#   USE_TENT             1          1 = build TENT into the wheel.
#   CUDA_IMAGE_PREFIX    dk.sc4.ai:10443/
#   PIP_INDEX_URL        https://pypi.tuna.tsinghua.edu.cn/simple
#   DOCKERFILE           docker/mooncake.Dockerfile
#   BUILDKIT             1          Set to 0 to disable BuildKit.
#   OUTPUT_DIR           dist       Local directory to extract the wheel into.
#   SKIP_UPLOAD          0          1 = build + extract only, skip OSS upload.
#   OSSUTIL              $HOME/ossutil64
#                                   Path to the ossutil binary.
#
# OSS destination (fixed): oss://siliconllm/llm-static/whl/mooncake/
# The last path segment is the upload timestamp in MMDDHHMM format (e.g. 12241700).
# =============================================================================

set -e
set -o pipefail

# Resolve repo root so the script can be run from anywhere.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
cd "${REPO_ROOT}"

# ---- Build args (env-overridable) -------------------------------------------
# CUDA 13 wheels produce the cuda13-variant package name by default;
# CUDA >= 13 builds produce the mooncake-transfer-engine-cuda13 package.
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
DOCKERFILE="${DOCKERFILE:-docker/mooncake.Dockerfile}"
BUILDKIT="${BUILDKIT:-1}"
OUTPUT_DIR="${OUTPUT_DIR:-dist}"
SKIP_UPLOAD="${SKIP_UPLOAD:-0}"
OSSUTIL="${OSSUTIL:-$HOME/ossutil64}"

# Fixed OSS destination prefix; only the final date segment is dynamic.
OSS_PREFIX="oss://siliconllm/llm-static/whl/mooncake"

export DOCKER_BUILDKIT="${BUILDKIT}"

# ---- pybind11 submodule commit (gitlink; no host checkout required) --------
PYBIND11_COMMIT="$(git rev-parse HEAD:extern/pybind11)"

# ---- Wheel version suffix from git describe --tags --------------------------
GIT_DESCRIBE="$(git describe --tags --always --match 'v*' 2>/dev/null || git rev-parse --short HEAD)"
WHEEL_VERSION_SUFFIX="$(echo "${GIT_DESCRIBE}" | sed 's/^v//; s/-/./g')"

SHORT_COMMIT="$(git rev-parse --short HEAD)"

echo "=== Mooncake wheel build + upload ==="
echo "  repo:       ${REPO_ROOT}"
echo "  branch:     $(git branch --show-current 2>/dev/null || echo detached)"
echo "  commit:     ${SHORT_COMMIT}"
echo "  describe:   ${GIT_DESCRIBE}"
echo "  wheel ver:  +${WHEEL_VERSION_SUFFIX} (local version suffix)"
echo "  dockerfile: ${DOCKERFILE}"
echo "  build args: CUDA=${CUDA_VERSION} UBUNTU=${UBUNTU_VERSION} PYTHON=${PYTHON_VERSION} EP=${BUILD_WITH_EP} TENT=${USE_TENT}"
echo "  output:     ${OUTPUT_DIR}/"
[ "${SKIP_UPLOAD}" = "1" ] && echo "  upload:     SKIPPED" || echo "  oss prefix: ${OSS_PREFIX}/<MMDDHHMM>/"
echo

# ---- 1. Build the wheel-export stage and stream the wheel to OUTPUT_DIR ------
# Uses BuildKit `--output type=local` to extract the wheel built in the builder
# stage directly to the host without running a container. This is required
# under rootless nerdctl, where `docker cp` from a stopped container (created
# via `docker create`) fails with "cannot use cp with stopped containers in
# rootless mode". A tagged builder image is no longer produced.
rm -rf "${OUTPUT_DIR}"
mkdir -p "${OUTPUT_DIR}"
docker build \
    --target wheel-export \
    --output type=local,dest="${OUTPUT_DIR}" \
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
    -f "${DOCKERFILE}" \
    .

# Match both mooncake_transfer_engine-*.whl and the cuda13-variant name
# (mooncake_transfer_engine_cuda13-*.whl) produced by the CU13_BUILD pass.
WHEEL="$(ls "${OUTPUT_DIR}"/mooncake_transfer_engine*.whl 2>/dev/null | head -1)"
if [ -z "${WHEEL}" ]; then
    echo "ERROR: no wheel found in ${OUTPUT_DIR}/ after extraction." >&2
    exit 1
fi
WHEEL_NAME="$(basename "${WHEEL}")"
WHEEL_SIZE="$(du -h "${WHEEL}" | cut -f1)"

echo
echo "=== Wheel built ==="
echo "  file:  ${WHEEL_NAME}"
echo "  size:  ${WHEEL_SIZE}"
echo "  path:  ${WHEEL}"

# ---- 2. Upload to OSS (unless SKIP_UPLOAD=1) --------------------------------
if [ "${SKIP_UPLOAD}" = "1" ]; then
    echo
    echo "=== Upload skipped (SKIP_UPLOAD=1) ==="
    exit 0
fi

if [ ! -x "${OSSUTIL}" ]; then
    echo "ERROR: ossutil not found or not executable at: ${OSSUTIL}" >&2
    echo "  Set OSSUTIL=<path> or install ossutil." >&2
    exit 1
fi

OSS_DATE_DIR="$(date '+%m%d%H%M')"
OSS_TARGET="${OSS_PREFIX}/${OSS_DATE_DIR}/"

echo
echo "=== Uploading to OSS ==="
echo "  target: ${OSS_TARGET}"
"${OSSUTIL}" cp "${WHEEL}" "${OSS_TARGET}" -f

echo
echo "=== Done ==="
echo "  wheel:   ${WHEEL_NAME} (${WHEEL_SIZE})"
echo "  oss url: ${OSS_TARGET}${WHEEL_NAME}"
