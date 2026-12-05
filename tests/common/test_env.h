// SPDX-License-Identifier: MS-PL
#pragma once

#include <windows.h>

// True when the CI environment variable is set (GitHub Actions sets CI=true).
// Wall-clock timing assertions are skipped there: a loaded runner can stretch them.
inline bool RunningOnCi() noexcept
{
    return GetEnvironmentVariableW(L"CI", nullptr, 0) != 0;
}
