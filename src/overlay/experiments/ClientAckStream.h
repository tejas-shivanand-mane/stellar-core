// Copyright 2026 Stellar Development Foundation and contributors. Licensed
// under the Apache License, Version 2.0. See the COPYING file at the root
// of this distribution or at http://www.apache.org/licenses/LICENSE-2.0

#pragma once

#include "xdrpp/endian.h"
#include <cerrno>
#include <map>
#include <memory>
#include <mutex>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace stellar::experiment
{
// The reader thread owns the connection. Queued requests keep weak references
// so delayed ACKs cannot reach a new connection that reused this descriptor.
class ClientAckStream
{
    int const mFd;
    std::mutex mWriteMutex;
    bool mFailed = false;

  public:
    explicit ClientAckStream(int fd) : mFd(fd) {}
    ~ClientAckStream() { ::close(mFd); }
    int fd() const { return mFd; }

    bool
    sendNetworkIds(uint64_t const* ids, size_t count)
    {
        // Immediate READ replies and committed writes share one byte stream.
        std::lock_guard<std::mutex> lock(mWriteMutex);
        if (mFailed)
            return false;
        auto bytes = reinterpret_cast<char const*>(ids);
        size_t remaining = count * sizeof(*ids);
        while (remaining)
        {
            ssize_t sent = ::send(mFd, bytes, remaining, MSG_NOSIGNAL);
            if (sent < 0 && errno == EINTR)
                continue;
            if (sent <= 0)
            {
                // After a partial frame it is unsafe to write another ID.
                mFailed = true;
                ::shutdown(mFd, SHUT_RDWR);
                return false;
            }
            bytes += sent;
            remaining -= sent;
        }
        return true;
    }
};

struct ClientAck
{
    uint64_t batchId;
    std::weak_ptr<ClientAckStream> connection;
};

inline size_t
sendCommittedAcks(std::vector<ClientAck> const& acks)
{
    using Connection = std::weak_ptr<ClientAckStream>;
    std::map<Connection, std::vector<uint64_t>, std::owner_less<Connection>> grouped;
    for (auto const& ack : acks)
        grouped[ack.connection].push_back(xdr::swap64le(ack.batchId));

    size_t failedConnections = 0;
    for (auto const& [connection, ids] : grouped)
        if (auto stream = connection.lock())
            if (!stream->sendNetworkIds(ids.data(), ids.size()))
                ++failedConnections;
    return failedConnections;
}
}
