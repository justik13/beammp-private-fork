/*
 Copyright (C) 2024 BeamMP Ltd., BeamMP team and contributors.
 Licensed under AGPL-3.0 (or later), see <https://www.gnu.org/licenses/>.
 SPDX-License-Identifier: AGPL-3.0-or-later
*/

#pragma once
#include "Logger.h"
#include "Utils.h"

#include <string>
class HTTP {
public:
    static std::string Get(const std::string& IP, long timeoutSec = 30);
    static bool ProgressBar(size_t c, size_t t);
public:
    static bool isDownload;
};
