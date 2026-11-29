#include "overlay/experiments/ClientAckStream.h"
#include <algorithm>
#include <cassert>
#include <thread>

using namespace stellar::experiment;

int
main()
{
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    auto first = std::make_shared<ClientAckStream>(a[0]);
    auto second = std::make_shared<ClientAckStream>(b[0]);
    std::vector<ClientAck> requests;
    for (uint64_t id = 1; id <= 100; ++id)
        requests.push_back({id, id % 2 ? first : second});
    assert(sendCommittedAcks(requests) == 0);
    uint64_t buffer[50];
    for (int i = 0; i < 2; ++i)
    {
        assert(recv(i ? b[1] : a[1], buffer, sizeof(buffer), MSG_WAITALL) ==
               sizeof(buffer));
        for (uint64_t j = 0; j < 50; ++j)
            assert(xdr::swap64le(buffer[j]) == 2 * j + i + 1);
    }

    // Expired ACKs cannot target a different connection reusing the same fd.
    first.reset();
    close(a[1]);
    int replacement[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, replacement) == 0);
    assert(replacement[0] == a[0]);
    first = std::make_shared<ClientAckStream>(replacement[0]);
    assert(sendCommittedAcks({requests.front(), {123, first}}) == 0);
    assert(recv(replacement[1], buffer, sizeof(uint64_t), MSG_WAITALL) == 8);
    assert(xdr::swap64le(buffer[0]) == 123);
    close(replacement[1]);
    assert(sendCommittedAcks({{124, first}}) == 1);

    // Force the large batch through a small socket buffer while an independent
    // thread sends an immediate READ reply on the same connection.
    int small = 4096;
    assert(setsockopt(b[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)) == 0);
    requests.clear();
    constexpr uint64_t count = 12000;
    for (uint64_t i = 1; i <= count; ++i)
        requests.push_back({i, second});
    std::thread writer([&] { assert(sendCommittedAcks(requests) == 0); });
    uint64_t readId = xdr::swap64le(count + 1);
    std::thread readerAck([&] { assert(second->sendNetworkIds(&readId, 1)); });
    std::vector<uint64_t> ids(count + 1);
    auto size = ids.size() * sizeof(uint64_t);
    assert(recv(b[1], ids.data(), size, MSG_WAITALL) == static_cast<ssize_t>(size));
    writer.join();
    readerAck.join();
    assert(ids.front() == readId || ids.back() == readId);
    ids.erase(std::find(ids.begin(), ids.end(), readId));
    for (uint64_t i = 0; i < count; ++i)
        assert(xdr::swap64le(ids[i]) == i + 1);
    close(b[1]);
}
