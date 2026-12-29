#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Configure, build and test Nimbus Photos in ./build (RelWithDebInfo, Ninja).
set -euo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
build="${root}/build"

cmake -S "${root}" -B "${build}" -G Ninja \
    -DNIMBUS_FAKE_ICLOUD=ON \
    -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
    -DBUILD_TESTING=ON

cmake --build "${build}" --parallel

ctest --test-dir "${build}" --output-on-failure
