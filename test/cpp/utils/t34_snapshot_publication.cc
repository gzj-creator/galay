#include <galay/cpp/galay-utils/common/snapshot.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <thread>

namespace {

struct PausedCopy {
    static inline std::atomic<bool> entered{false};
    static inline std::atomic<bool> resume{false};
    static inline thread_local bool pause = false;

    PausedCopy() = default;
    PausedCopy(const PausedCopy& other) {
        if (pause) {
            entered.store(true);
            entered.notify_one();
            resume.wait(false);
        }
        version = other.version;
    }

    unsigned version = 0;
};

bool stalled_reader_does_not_block_publication()
{
    using namespace std::chrono_literals;
    std::shared_ptr<const PausedCopy> saved;
    {
        galay::utils::detail::SnapshotCell<PausedCopy> cell;
        std::weak_ptr<const PausedCopy> original = cell.load();
        unsigned observed = 1;
        std::thread reader([&] {
            PausedCopy::pause = true;
            observed = cell.copy().version;
        });
        PausedCopy::entered.wait(false);
        auto publisher = std::async(std::launch::async, [&] {
            for (unsigned i = 0; i != 64; ++i) {
                cell.update([](PausedCopy& next) { ++next.version; return true; });
            }
        });
        const bool ready = publisher.wait_for(2s) == std::future_status::ready;
        const bool pinned = !original.expired();
        PausedCopy::resume.store(true);
        PausedCopy::resume.notify_one();
        reader.join();
        publisher.get();
        if (!ready || !pinned || observed != 0 || !original.expired()) return false;
        saved = cell.load();
        cell.update([](PausedCopy& next) { ++next.version; return false; });
        if (cell.load() != saved) return false;
    }
    return saved->version == 64;
}

} // namespace

int main()
{
    if (!stalled_reader_does_not_block_publication()) {
        std::cerr << "reader pin blocked publication or leaked a snapshot\n";
        return 1;
    }
    std::cout << "snapshot publication PASS\n";
}
