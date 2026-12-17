/**
 * \file BuildInfo.hpp
 * \brief Per-build stamp values that change on every CMake configure
 *
 * These values sit behind functions on purpose, so that a reconfigure recompiles one source file only.
 * Do not move them back into libslic3r_version.h: almost every source file includes that header.
 */
#pragma once

namespace Slic3r {

/**
 * \brief Time of the CMake configure that produced this binary, as "YYYYMMDD-HHMMSS"
 */
const char* build_time();

/**
 * \brief Git commit of the source tree at configure time
 *
 * \note Empty in public release builds. An incremental build without a reconfigure can report an older commit.
 */
const char* build_commit();

/**
 * \brief Output of `git describe --tags --always --dirty` at configure time, such as "v02.09.02.65-4-ge4c3f2ae7-dirty"
 *
 * \note Empty when the source is not a git checkout. CMake reconfigures when HEAD moves, but not when the
 *       working tree only becomes dirty or clean.
 */
const char* build_git_describe();

} // namespace Slic3r
