// Deterministic server-side grouping of writes delivered by the clients.
#pragma once
#include "overlay/CustomProtocolTypes.h"
#include "overlay/experiments/ClientAckStream.h"
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <optional>
#include <string_view>
#include <map>
#include <mutex>
#include <set>

namespace stellar::experiment
{
// All replicas use exactly the same operation groups even if different
// client threads reach different replicas first.
inline std::optional<uint64_t>
clientOpGroup(std::string_view bytes, size_t size)
{
    if (!size)
        return {};
    uint64_t first = 0;
    for (size_t i = 0; i < size; ++i)
    {
        auto colon = bytes.find(':');
        auto next = bytes.find('|');
        if (colon == bytes.npos || colon > next ||
            (next == bytes.npos) != (i + 1 == size))
            return {};
        uint64_t id;
        auto end = bytes.data() + colon;
        auto result = std::from_chars(bytes.data(), end, id);
        if (result.ec != std::errc{} || result.ptr != end)
            return {};
        if (i == 0)
            first = id;
        if (first % size || id < first || id - first != i)
            return {};
        if (next != bytes.npos)
            bytes.remove_prefix(next + 1);
    }
    return first / size;
}

class ClientOpWindow
{
    struct Group
    {
        std::map<uint64_t, CustomTransaction> ops;
        std::vector<ClientAck> acks;
        bool taken = false;
        std::chrono::steady_clock::time_point filledAt{};
    };
    size_t const mSize;
    uint64_t mFirst = 0;
    std::map<uint64_t, Group> mGroups;
    std::set<uint64_t> mFinished;
    mutable std::mutex mMutex;
    std::condition_variable mSpace;

  public:
    explicit ClientOpWindow(size_t size) : mSize(size) {}
    enum class Admission { Buffered, Ready, Committed };

    Admission
    insert(CustomTransaction txn, ClientAck const& ack, bool reply)
    {
        auto group = txn.txnId / mSize;
        std::unique_lock lock(mMutex);
        mSpace.wait(lock, [&] { return group < mFirst || group - mFirst < 2; });
        if (group < mFirst || mFinished.count(group))
            return Admission::Committed;
        auto& g = mGroups[group];
        if (reply)
            g.acks.push_back(ack);
        if (g.taken)
            return Admission::Buffered;
        g.ops.try_emplace(txn.txnId, std::move(txn));
        if (g.ops.size() != mSize)
            return Admission::Buffered;
        if (g.filledAt == std::chrono::steady_clock::time_point{})
            g.filledAt = std::chrono::steady_clock::now();
        return Admission::Ready;
    }

    // Write IDs are interleaved across client processes, independently of READs.
    // Assemble the same bytes at every replica even if its sockets interleave.
    bool
    take(TransactionBatch& batch, std::chrono::steady_clock::time_point* filledAt = nullptr)
    {
        std::lock_guard lock(mMutex);
        for (uint64_t index = mFirst; index - mFirst < 2; ++index)
        {
            if (mFinished.count(index))
                continue;
            auto it = mGroups.find(index);
            if (it == mGroups.end())
                return false;
            auto& g = it->second;
            if (g.taken)
                continue;
            if (g.ops.size() != mSize)
                return false;
            batch.transactions.clear();
            batch.transactions.reserve(mSize);
            for (auto& item : g.ops)
                batch.transactions.push_back(std::move(item.second));
            if (filledAt)
                *filledAt = g.filledAt;
            g.ops.clear();
            g.taken = true;
            return true;
        }
        return false;
    }

    bool
    executed(uint64_t group) const
    {
        std::lock_guard lock(mMutex);
        return group < mFirst || mFinished.count(group);
    }

    // Called after local execution. A replica may commit from a proposal
    // before the matching client frames reach its socket reader.
    std::vector<ClientAck>
    finish(uint64_t group)
    {
        std::vector<ClientAck> acks;
        {
            std::lock_guard lock(mMutex);
            if (group < mFirst)
                return acks;
            auto it = mGroups.find(group);
            if (it != mGroups.end())
            {
                acks = std::move(it->second.acks);
                mGroups.erase(it);
            }
            mFinished.insert(group);
            while (mFinished.erase(mFirst))
                ++mFirst;
        }
        mSpace.notify_all();
        return acks;
    }
};

ClientOpWindow& clientOpWindow();
}
