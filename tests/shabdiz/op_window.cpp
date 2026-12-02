// One client, interleaved connections, and local commits racing socket delivery.
#include "overlay/experiments/ShabdizOpWindow.h"
#include <cassert>
#include <chrono>
#include <future>

using stellar::experiment::ShabdizOpWindow;

int
main()
{
    using Status = ShabdizOpWindow::Admission;
    ShabdizOpWindow window(2);
    auto insert = [&](uint64_t id) {
        return window.insert({id, "UPDATE k v", 0, "client"}, {id, {}}, true);
    };
    TransactionBatch batch;
    insert(3);
    insert(1);
    insert(2);
    assert(!window.take(batch));
    assert(insert(0) == Status::Ready);
    assert(window.take(batch) && batch.transactions[0].txnId == 0 &&
           batch.transactions[1].txnId == 1);
    assert(window.take(batch) && batch.transactions[0].txnId == 2 &&
           batch.transactions[1].txnId == 3);
    assert(!window.take(batch));
    auto next = std::async(std::launch::async, [&] { return insert(4); });
    using namespace std::chrono_literals;
    assert(next.wait_for(10ms) == std::future_status::timeout);
    assert(window.finish(0).size() == 2);
    assert(next.get() == Status::Buffered);
    assert(insert(1) == Status::Committed);
    assert(window.finish(1).size() == 2);

    // The primary had just one of the two operations when a peer's proposal committed.
    assert(window.finish(2).size() == 1);
    assert(insert(5) == Status::Committed);
    assert(window.executed(0) && window.executed(2) && !window.executed(3));
    assert(window.finish(4).empty());
    assert(insert(9) == Status::Committed && !window.executed(3));
    assert(!window.take(batch));
}
