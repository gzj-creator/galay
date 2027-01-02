/**
 * @file result_arena.hpp
 * @brief 关系型数据库结果集共用的连续块单元格内存池与回滚检查点。
 */

#ifndef GALAY_UTILS_BUFFER_RESULT_ARENA_HPP
#define GALAY_UTILS_BUFFER_RESULT_ARENA_HPP

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace galay::utils
{

struct ResultArenaCell
{
    uint32_t block_idx = 0;
    uint32_t offset = 0;
    uint32_t length = 0;
    bool is_null = true;
};

struct ResultArena
{
    std::vector<std::string> blocks;
    std::vector<ResultArenaCell> cells;
    size_t next_block_capacity = 4096;

    void reserve_cells(size_t total_cells)
    {
        if (cells.capacity() < total_cells) {
            cells.reserve(total_cells);
        }
    }

    void append_null()
    {
        cells.push_back(ResultArenaCell{0, 0, 0, true});
    }

    void append_bytes(const char* data, size_t len)
    {
        if (len == 0) {
            cells.push_back(ResultArenaCell{0, 0, 0, false});
            return;
        }
        if (data == nullptr) {
            append_null();
            return;
        }
        if (len > std::numeric_limits<uint32_t>::max()) {
            // 保持 cells 数量与行列布局一致，避免静默漏写导致后续所有单元格错位。
            append_null();
            return;
        }
        if (blocks.empty() ||
            blocks.back().size() > std::numeric_limits<uint32_t>::max() - len ||
            blocks.back().size() + len > blocks.back().capacity()) {
            const size_t cap = len > next_block_capacity ? len : next_block_capacity;
            std::string block;
            block.reserve(cap);
            blocks.push_back(std::move(block));
            if (next_block_capacity < (1ULL << 20)) {
                next_block_capacity <<= 1;
            }
        }
        std::string& cur = blocks.back();
        const uint32_t block_idx = static_cast<uint32_t>(blocks.size() - 1);
        const uint32_t offset = static_cast<uint32_t>(cur.size());
        cur.append(data, len);
        cells.push_back(ResultArenaCell{block_idx, offset, static_cast<uint32_t>(len), false});
    }

    [[nodiscard]] std::string_view cell_view(const ResultArenaCell& cell) const noexcept
    {
        if (cell.is_null || cell.length == 0) {
            return {};
        }
        const std::string& blk = blocks[cell.block_idx];
        return std::string_view(blk.data() + cell.offset, cell.length);
    }

    [[nodiscard]] std::unique_ptr<ResultArena> clone() const
    {
        auto copy = std::make_unique<ResultArena>();
        copy->blocks.reserve(blocks.size());
        for (const auto& blk : blocks) {
            std::string dup;
            dup.reserve(blk.size());
            dup.assign(blk.data(), blk.size());
            copy->blocks.push_back(std::move(dup));
        }
        copy->cells = cells;
        copy->next_block_capacity = next_block_capacity;
        return copy;
    }
};

struct ResultArenaCheckpoint
{
    size_t cells_size = 0;
    size_t blocks_size = 0;
    size_t last_block_size = 0;

    [[nodiscard]] static ResultArenaCheckpoint capture(const ResultArena& arena) noexcept
    {
        return ResultArenaCheckpoint{
            arena.cells.size(),
            arena.blocks.size(),
            arena.blocks.empty() ? 0 : arena.blocks.back().size(),
        };
    }

    void rollback(ResultArena& arena) const noexcept
    {
        arena.cells.resize(cells_size);
        while (arena.blocks.size() > blocks_size) {
            arena.blocks.pop_back();
        }
        if (!arena.blocks.empty() && blocks_size > 0) {
            arena.blocks.back().resize(last_block_size);
        }
    }
};

} // namespace galay::utils

#endif // GALAY_UTILS_BUFFER_RESULT_ARENA_HPP
