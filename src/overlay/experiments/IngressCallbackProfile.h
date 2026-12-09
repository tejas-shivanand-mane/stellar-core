// Local experiment diagnostics. Only the ingress main thread enables its history.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace stellar::experiment::ingressProfile
{
inline int64_t
nowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct State
{
    uint64_t callback = 0;
    char const* work = "body";
};

struct Span
{
    uint64_t id;
    char const* relation;
    char const* callback;
    char const* work;
    int64_t us;
};

class History
{
    struct Change
    {
        int64_t at;
        State state;
    };
    struct Callback
    {
        uint64_t id;
        int64_t start;
        char const* name;
    };

    static constexpr size_t CAPACITY = 4096;
    std::array<Change, CAPACITY> mChanges{};
    std::array<Callback, CAPACITY> mCallbacks{};
    uint64_t mWritten = 0, mNextID = 0;
    // Queue names can disappear with their actions. Own a bounded stable label.
    std::map<std::string, std::string, std::less<>> mNames;

    char const*
    label(std::string_view name)
    {
        auto it = mNames.find(name);
        if (it != mNames.end())
            return it->second.c_str();
        if (name.empty() || name.size() > 128 || mNames.size() == 128)
            return "other_action";
        std::string word(name);
        for (auto& c : word)
            if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
                !(c >= '0' && c <= '9') && c != '_')
                c = '_';
        return mNames.emplace(std::string(name), std::move(word)).first->second.c_str();
    }

  public:
    State state{};
    explicit History(int64_t at) { change({}, at); }

    void
    change(State next, int64_t at)
    {
        state = next;
        mChanges[mWritten++ % CAPACITY] = {at, state};
    }

    void
    begin(std::string_view name, int64_t at)
    {
        auto id = ++mNextID;
        mCallbacks[id % CAPACITY] = {id, at, label(name)};
        change({id, "body"}, at);
    }

    // Once the native decoder knows the message type, identify the entire
    // dispatch, including time spent before that decoder ran.
    void
    identify(char const* name)
    {
        auto& cb = mCallbacks[state.callback % CAPACITY];
        if (state.callback && cb.id == state.callback)
            cb.name = name;
    }

    // Return clipped, nonoverlapping work in chronological order. The target
    // handler has already started and its scheduler action is still active.
    bool
    describe(int64_t ready, int64_t handler, std::vector<Span>& spans) const
    {
        if (!state.callback || mCallbacks[state.callback % CAPACITY].id != state.callback ||
            ready <= 0 || handler < ready)
            return false;
        auto first = mWritten > CAPACITY ? mWritten - CAPACITY : 0;
        if (mChanges[first % CAPACITY].at > ready)
            return false;
        int64_t end = handler;
        for (auto i = mWritten; i > first; --i)
        {
            auto const& c = mChanges[(i - 1) % CAPACITY];
            if (c.at >= end && c.at > ready)
                continue;
            auto id = c.state.callback;
            auto const& cb = mCallbacks[id % CAPACITY];
            if (id && cb.id != id)
                return false;
            auto us = end - std::max(ready, c.at);
            if (us > 0 || c.at <= ready)
                spans.push_back({id, "", id ? cb.name : "unattributed", c.state.work, us});
            if (c.at <= ready)
                break;
            end = c.at;
        }
        std::reverse(spans.begin(), spans.end());
        auto initial = spans.front().id;
        for (auto& span : spans)
        {
            if (!span.id)
                span.relation = "unattributed";
            else if (span.id == state.callback)
                span.relation = "own_dispatch";
            else if (span.id == initial)
                span.relation = "at_ready";
            else if (mCallbacks[span.id % CAPACITY].start < ready)
                span.relation = "resumed";
            else
                span.relation = "ahead";
        }
        return true;
    }
};

inline thread_local History* history = nullptr;

inline void
enable()
{
    static thread_local auto storage = std::make_unique<History>(nowUs());
    history = storage.get();
}

// Both guards remember whether profiling was enabled at entry. A callback
// may initialize the protocol (and turn profiling on) partway through.
class ActionScope
{
    History* mHistory = history;
    State mPrevious{};

  public:
    explicit ActionScope(std::string_view name)
    {
        if (mHistory)
        {
            mPrevious = mHistory->state;
            mHistory->begin(name, nowUs());
        }
    }
    ~ActionScope()
    {
        if (mHistory)
            mHistory->change(mPrevious, nowUs());
    }
    ActionScope(ActionScope const&) = delete;
};

class WorkScope
{
    History* mHistory = history;
    State mPrevious{};

  public:
    explicit WorkScope(char const* work)
    {
        if (mHistory)
        {
            mPrevious = mHistory->state;
            mHistory->change({mPrevious.callback, work}, nowUs());
        }
    }
    ~WorkScope()
    {
        if (mHistory)
            mHistory->change(mPrevious, nowUs());
    }
    WorkScope(WorkScope const&) = delete;
};

inline void
identify(char const* callback)
{
    if (history)
        history->identify(callback);
}
}
