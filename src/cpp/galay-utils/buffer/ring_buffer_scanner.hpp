/**
 * @file ring_buffer_scanner.hpp
 * @brief 环形缓冲区批量零拷贝帧扫描器
 * @author galay-utils
 * @version 1.0.0
 *
 * @details 封装环形缓冲区上的“连续段零拷贝指针游标快路径 + 跨环绕边界线性暂存慢路径 +
 *          单次批量 consume + 部分交付错误边界保护”通用扫描骨架，供上层协议
 *          （WS / HTTP / RPC 等）复用。
 */

#ifndef GALAY_UTILS_BUFFER_RING_BUFFER_SCANNER_HPP
#define GALAY_UTILS_BUFFER_RING_BUFFER_SCANNER_HPP

#include "ring_buffer.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

namespace galay::utils {

/**
 * @brief 单步连续帧扫描状态
 */
enum class RingScanStatus : uint8_t {
    kContinue,  ///< 成功解析并交付一帧，继续扫描下一帧
    kStop,      ///< 成功解析并交付一帧，业务回调主动停止本次批处理
    kNeedMore,  ///< 当前连续切片不足一帧，等待更多数据或跨段线性化
    kError,     ///< 协议解析错误
};

/**
 * @brief 单步连续帧扫描结果
 * @tparam ErrorT 协议错误类型
 */
template <typename ErrorT>
struct RingScanStep {
    RingScanStatus status = RingScanStatus::kNeedMore;
    size_t consumed = 0;
    std::optional<ErrorT> error{};

    static RingScanStep advance(size_t bytes, bool keep_going = true) noexcept {
        RingScanStep step;
        step.status = keep_going ? RingScanStatus::kContinue : RingScanStatus::kStop;
        step.consumed = bytes;
        return step;
    }

    static RingScanStep need_more(size_t min_required_bytes = 0) noexcept {
        RingScanStep step;
        step.status = RingScanStatus::kNeedMore;
        step.consumed = min_required_bytes;
        return step;
    }

    static RingScanStep fail(ErrorT err) noexcept(std::is_nothrow_move_constructible_v<ErrorT>) {
        RingScanStep step;
        step.status = RingScanStatus::kError;
        step.error.emplace(std::move(err));
        return step;
    }
};

/**
 * @brief 环形缓冲区一轮批量扫描汇总结果
 * @tparam ErrorT 协议错误类型
 */
template <typename ErrorT>
struct RingScanOutcome {
    size_t delivered = 0;          ///< 本轮已交付给业务的完整帧数
    bool stopped = false;          ///< 业务回调是否返回 false 主动停止
    std::optional<ErrorT> error{}; ///< 当 delivered == 0 且遇到解析错误时记录错误
};

/**
 * @brief 统一调用批量帧接收回调（支持返回 void 或 bool）
 * @return true 表示继续扫描下一帧；false 表示停止当前批次
 */
template <typename Visitor, typename View>
inline bool invoke_batch_visitor(Visitor&& visitor, View&& view) {
    using ResultT = std::invoke_result_t<Visitor, View>;
    static_assert(std::is_void_v<ResultT> || std::is_same_v<ResultT, bool>,
                  "Batch frame visitor must return void or bool");
    if constexpr (std::is_same_v<ResultT, bool>) {
        return std::invoke(std::forward<Visitor>(visitor), std::forward<View>(view));
    } else {
        std::invoke(std::forward<Visitor>(visitor), std::forward<View>(view));
        return true;
    }
}

namespace detail {

template <typename RingBufferT>
inline size_t extract_ring_read_segments(
    const RingBufferT& ring_buffer,
    std::array<std::string_view, 2>& out) noexcept {
    if constexpr (requires(const RingBufferT& rb,
                           std::array<std::span<const std::byte>, 2>& spans) {
                      { rb.read_spans(spans) } -> std::convertible_to<size_t>;
                  }) {
        std::array<std::span<const std::byte>, 2> spans{};
        const size_t n = ring_buffer.read_spans(spans);
        size_t count = 0;
        for (size_t i = 0; i < n && i < 2; ++i) {
            if (!spans[i].empty()) {
                out[count++] = std::string_view(
                    reinterpret_cast<const char*>(spans[i].data()),
                    spans[i].size());
            }
        }
        return count;
    }
#if GALAY_UTILS_RING_BUFFER_HAS_IOVEC
    else if constexpr (requires(const RingBufferT& rb, struct iovec* iov) {
                           { rb.get_read_iovecs(iov, size_t{2}) } -> std::convertible_to<size_t>;
                       }) {
        std::array<struct iovec, 2> iov{};
        const size_t n = ring_buffer.get_read_iovecs(iov.data(), iov.size());
        size_t count = 0;
        for (size_t i = 0; i < n && i < 2; ++i) {
            if (iov[i].iov_base != nullptr && iov[i].iov_len > 0) {
                out[count++] = std::string_view(
                    static_cast<const char*>(iov[i].iov_base),
                    iov[i].iov_len);
            }
        }
        return count;
    }
#endif
    else {
        static_assert(sizeof(RingBufferT) == 0,
                      "RingBufferT must provide read_spans(...) or get_read_iovecs(...)");
        return 0;
    }
}

template <typename ErrorT, typename StepFn>
inline RingScanStep<ErrorT> invoke_ring_scan_step(
    StepFn& step_fn,
    const char* data,
    size_t len,
    bool is_contiguous_all) {
    if constexpr (std::is_invocable_v<StepFn&, const char*, size_t, bool>) {
        return std::invoke(step_fn, data, len, is_contiguous_all);
    } else {
        return std::invoke(step_fn, data, len);
    }
}

template <typename ErrorT, typename StepFn>
inline size_t scan_contiguous_slice(
    const char* base,
    size_t total_len,
    bool is_contiguous_all,
    StepFn& step_fn,
    RingScanOutcome<ErrorT>& outcome,
    bool* deferred_error = nullptr,
    size_t* out_min_required = nullptr) {
    if (out_min_required != nullptr) {
        *out_min_required = 0;
    }
    size_t cursor = 0;
    while (cursor < total_len) {
        auto step = invoke_ring_scan_step<ErrorT>(
            step_fn, base + cursor, total_len - cursor, is_contiguous_all);
        if (step.status == RingScanStatus::kContinue ||
            step.status == RingScanStatus::kStop) {
            if (step.consumed == 0 || step.consumed > (total_len - cursor)) {
                break;
            }
            cursor += step.consumed;
            ++outcome.delivered;
            if (step.status == RingScanStatus::kStop) {
                outcome.stopped = true;
                break;
            }
            continue;
        }
        if (step.status == RingScanStatus::kNeedMore) {
            if (out_min_required != nullptr) {
                *out_min_required = step.consumed;
            }
            break;
        }
        if (outcome.delivered == 0) {
            outcome.error = std::move(step.error);
        } else if (deferred_error != nullptr) {
            *deferred_error = true;
        }
        break;
    }
    return cursor;
}

} // namespace detail

/**
 * @brief 在环形缓冲区上执行批量零拷贝帧扫描
 * @tparam ErrorT 协议错误类型
 * @tparam RingBufferT 环形缓冲区类型（需提供 read_spans 或 get_read_iovecs 以及 consume）
 * @tparam ScratchBufferT 线性跨段暂存容器（如 std::string 或 std::vector<char>）
 * @tparam StepFn 单帧解析与交付回调：`(const char* data, size_t len[, bool is_contiguous_all]) -> RingScanStep<ErrorT>`
 *
 * @details
 * 1. 快路径：直接在首段连续内存上用指针游标循环解析并回调，整批仅执行一次 `consume`；
 *    若首段恰好在帧边界耗尽且存在环绕尾段，自动切换至第二段继续零拷贝扫描。
 * 2. 慢路径：仅当帧物理跨越 `Vector` 环形缓冲首尾两段时，才将剩余两段合并进 `linear_scratch` 扫描。
 * 3. 错误边界：若已成功交付至少 1 帧后遇到后续帧错误，仅消费已交付帧并返回成功，把错误留给下一次调用。
 */
template <typename ErrorT, typename RingBufferT, typename ScratchBufferT, typename StepFn>
inline RingScanOutcome<ErrorT> scan_ring_buffer_frames(
    RingBufferT& ring_buffer,
    ScratchBufferT& linear_scratch,
    StepFn&& step_fn) {
    RingScanOutcome<ErrorT> outcome{};
    std::array<std::string_view, 2> segs{};

    while (true) {
        const size_t count = detail::extract_ring_read_segments(ring_buffer, segs);
        if (count == 0 || segs[0].empty()) return outcome;

        bool deferred_error = false;
        size_t required = 0;
        size_t consumed = 0;
        const auto scan = [&](std::string_view bytes, bool complete) {
            consumed = detail::scan_contiguous_slice<ErrorT>(
                bytes.data(), bytes.size(), complete, step_fn, outcome, &deferred_error, &required);
            if (consumed > 0) ring_buffer.consume(consumed);
        };
        scan(segs[0], count == 1);
        if (count == 1 || outcome.error || outcome.stopped || deferred_error) return outcome;
        if (consumed == segs[0].size()) continue;

        const auto first = segs[0].substr(consumed);
        const size_t total = first.size() + segs[1].size();
        if (required > total) return outcome;

        constexpr size_t kStraddleProbeBytes = 128;
        const bool probe = required > first.size() && required <= kStraddleProbeBytes &&
                           total > kStraddleProbeBytes;
        const size_t initial = probe ? kStraddleProbeBytes : total;
        linear_scratch.resize(initial);
        std::memcpy(linear_scratch.data(), first.data(), first.size());
        std::memcpy(linear_scratch.data() + first.size(), segs[1].data(), initial - first.size());
        scan({linear_scratch.data(), initial}, !probe);
        if (!probe || outcome.error || outcome.stopped || deferred_error) return outcome;
        if (consumed > 0) continue;
        if (required > total) return outcome;

        linear_scratch.resize(total);
        std::memcpy(linear_scratch.data() + initial, segs[1].data() + (initial - first.size()), total - initial);
        scan({linear_scratch.data(), total}, true);
        return outcome;
    }
}

} // namespace galay::utils

#endif // GALAY_UTILS_BUFFER_RING_BUFFER_SCANNER_HPP
