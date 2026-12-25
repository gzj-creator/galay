#ifndef GALAY_UTILS_COMMON_SNAPSHOT_HPP
#define GALAY_UTILS_COMMON_SNAPSHOT_HPP

#include <atomic>
#include <memory>
#include <utility>

namespace galay::utils::detail {

// Immutable configuration with infrequent, possibly concurrent writers.
// Only access to a published node is pinned. A returned shared_ptr can
// outlive both the node and the cell, including across coroutine suspension.
template<typename Value>
class SnapshotCell {
    struct Node {
        std::shared_ptr<const Value> value;
        Node* retired_next = nullptr;
    };

    static_assert(std::atomic<Node*>::is_always_lock_free);
    static_assert(std::atomic<std::size_t>::is_always_lock_free);

    struct Pin {
        const SnapshotCell& cell;

        explicit Pin(const SnapshotCell& owner) noexcept : cell(owner) {
            cell.m_pins.fetch_add(1, std::memory_order_seq_cst);
        }
        ~Pin() {
            if (cell.m_pins.fetch_sub(1, std::memory_order_seq_cst) == 1) {
                cell.collect();
            }
        }
    };

public:
    SnapshotCell() : m_current(new Node{std::make_shared<const Value>()}) {}
    SnapshotCell(const SnapshotCell&) = delete;
    SnapshotCell& operator=(const SnapshotCell&) = delete;

    ~SnapshotCell() {
        delete m_current.load(std::memory_order_relaxed);
        destroy(m_retired.load(std::memory_order_relaxed));
    }

    [[nodiscard]] std::shared_ptr<const Value> load() const noexcept {
        Pin pin(*this);
        return m_current.load(std::memory_order_seq_cst)->value;
    }

    [[nodiscard]] Value copy() const {
        Pin pin(*this);
        return *m_current.load(std::memory_order_seq_cst)->value;
    }

    // The callback edits a private copy and can decline publication. It may
    // run again if a different writer published first; never perform I/O in it.
    template<typename Edit>
    void update(Edit edit) {
        for (;;) {
            auto prior = load();
            auto value = std::make_shared<Value>(*prior);
            if (!edit(*value)) {
                return;
            }
            auto next = std::make_unique<Node>(std::move(value));
            Pin pin(*this);
            auto* current = m_current.load(std::memory_order_seq_cst);
            if (current->value == prior &&
                m_current.compare_exchange_strong(current, next.get(), std::memory_order_seq_cst)) {
                // The pin protects the new node until ownership is transferred.
                (void)next.release();
                retire(current, current);
                return;
            }
        }
    }

private:
    static void destroy(Node* node) noexcept {
        while (node) {
            auto* next = node->retired_next;
            delete node;
            node = next;
        }
    }

    void retire(Node* first, Node* last) const noexcept {
        auto* head = m_retired.load(std::memory_order_relaxed);
        do {
            last->retired_next = head;
        } while (!m_retired.compare_exchange_weak(head, first, std::memory_order_release,
                                                  std::memory_order_relaxed));
    }

    void collect() const noexcept {
        if (!m_retired.load(std::memory_order_acquire)) return;
        auto* batch = m_retired.exchange(nullptr, std::memory_order_acq_rel);
        if (!batch) return;
        // Another publication may have joined the list after the last unpin.
        // Recheck *after* detaching, as in SignalHandler::reclaim_retired. Ordering
        // this check with the pin and current pointer prevents a stale load.
        if (m_pins.load(std::memory_order_seq_cst) == 0) {
            destroy(batch);
        } else {
            auto* tail = batch;
            while (tail->retired_next) tail = tail->retired_next;
            retire(batch, tail);
        }
    }

    std::atomic<Node*> m_current;
    mutable std::atomic<Node*> m_retired{nullptr};
    mutable std::atomic<std::size_t> m_pins{0};
};

} // namespace galay::utils::detail

#endif
