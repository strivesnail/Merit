// Copyright (c) Microsoft Corporation. All rights reserved.
// Licensed under the MIT license.

#pragma once

#include "common_includes.h"
#include "windows_customizations.h"

namespace diskann
{

DISKANN_DLLEXPORT int load_relayout_order(const std::string &path, std::vector<uint32_t> &order,
                                          uint64_t &nnodes_per_sector);

} // namespace diskann
