#include <galay/cpp/galay-http/common/iovec_utils.h>
#include <array>
#include <iostream>
#include <span>

int main() {
    std::array<char, 4> first{'a', 'b', 'c', 'd'};
    std::array<char, 3> second{'e', 'f', 'g'};

    galay::kernel::IoVecWriteState state;
    state.reserve(3);
    state.append({
        .iov_base = first.data(),
        .iov_len = first.size()
    });
    state.append({
        .iov_base = nullptr,
        .iov_len = 0
    });
    state.append({
        .iov_base = second.data(),
        .iov_len = second.size()
    });

    if (state.count() != 2) {
        std::cerr << "[T45] expected normalized count=2, got " << state.count() << "\n";
        return 1;
    }

    if (state.data() == nullptr || state.data()[0].iov_base != first.data() || state.data()[0].iov_len != first.size()) {
        std::cerr << "[T45] unexpected first window after normalize\n";
        return 1;
    }

    const size_t advanced = state.advance(5);
    if (advanced != 5) {
        std::cerr << "[T45] expected advance=5, got " << advanced << "\n";
        return 1;
    }

    if (state.count() != 1) {
        std::cerr << "[T45] expected remaining count=1, got " << state.count() << "\n";
        return 1;
    }

    if (state.data()[0].iov_base != (second.data() + 1) || state.data()[0].iov_len != 2) {
        std::cerr << "[T45] unexpected current window after advance\n";
        return 1;
    }

    std::vector<struct iovec> window;
    state.export_window(window);
    if (window.size() != 1 || window[0].iov_base != (second.data() + 1) || window[0].iov_len != 2) {
        std::cerr << "[T45] unexpected exported window after advance\n";
        return 1;
    }

    // R1-51 (9): BorrowedIovecs::assign must resolve copy_bounded_iovecs cleanly under two-phase lookup.
    std::array<struct iovec, 3> raw_iovs{{
        {.iov_base = first.data(), .iov_len = first.size()},
        {.iov_base = second.data(), .iov_len = second.size()},
        {.iov_base = first.data(), .iov_len = 1},
    }};
    galay::kernel::BorrowedIovecs<2> borrowed;
    borrowed.assign(raw_iovs.data(), raw_iovs.size());
    if (borrowed.size() != 2 ||
        borrowed[0].iov_base != first.data() || borrowed[0].iov_len != first.size() ||
        borrowed[1].iov_base != second.data() || borrowed[1].iov_len != second.size()) {
        std::cerr << "[T45] BorrowedIovecs::assign bounded copy mismatch\n";
        return 1;
    }
    borrowed.assign(nullptr, 2);
    if (!borrowed.empty() || borrowed.data() != nullptr) {
        std::cerr << "[T45] BorrowedIovecs::assign(nullptr) must reset to empty\n";
        return 1;
    }

    std::cout << "T45-IoVecWriteState PASS\n";
    return 0;
}
