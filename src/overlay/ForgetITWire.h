// Copyright 2026 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace stellar
{
// One dictionary per authenticated TCP connection. A view-1 PREPARE or VOTE1
// establishes the exact bytes advertised by that sender for that instance.
// Keeping only the newest instance bounds memory even if a replica stalls.
struct ForgetITWire
{
    struct Entry
    {
        uint64_t seq = 0;
        std::shared_ptr<std::string const> bytes;

        bool
        matches(uint64_t instance, std::string const& value) const
        {
            return bytes && seq == instance && *bytes == value;
        }
    };
    Entry sent, received;
    bool supportsReferences = false;
};
}
