/**
 * @file t207_timer_wheel_geometry.cc
 * @brief 验证单线程与多线程时间轮共用的五层几何计算。
 */

#include <galay/cpp/galay-kernel/common/timer_manager.hpp>
#include <galay/cpp/galay-kernel/common/timer_manager_mt.hpp>
#include <galay/cpp/galay-kernel/common/timer_wheel.hpp>

#include <cstdint>
#include <iostream>

namespace {

using TimingWheel = galay::kernel::detail::TimerWheelGeometry;

static_assert(TimingWheel::kWheel1Size == 256);
static_assert(TimingWheel::kWheel1Span == 256);
static_assert(TimingWheel::kWheel2Span == 16'384);
static_assert(TimingWheel::kWheel3Span == 1'048'576);
static_assert(TimingWheel::kWheel4Span == 67'108'864);
static_assert(TimingWheel::kWheel5Span == 4'294'967'296);

constexpr bool placed_at(TimingWheel::Placement placement, size_t layer, size_t slot)
{
    return placement.layer == layer && placement.slot == slot;
}
// 层号按“到期 tick − 游标”的距离选择，槽位取到期 tick 在该层对应的位。
static_assert(placed_at(TimingWheel::placement(0, 0), 0, 0));
static_assert(placed_at(TimingWheel::placement(255, 0), 0, 255));
static_assert(placed_at(TimingWheel::placement(256, 0), 1, 1));
static_assert(placed_at(TimingWheel::placement(16'383, 0), 1, 63));
static_assert(placed_at(TimingWheel::placement(16'384, 0), 2, 1));
static_assert(placed_at(TimingWheel::placement(1'048'575, 0), 2, 63));
static_assert(placed_at(TimingWheel::placement(1'048'576, 0), 3, 1));
static_assert(placed_at(TimingWheel::placement(67'108'863, 0), 3, 63));
static_assert(placed_at(TimingWheel::placement(67'108'864, 0), 4, 1));
// 游标落后真实时间时：到期 tick 259 距游标 0 已超出第 1 层跨度，不能放进第 1 层
// 的 259 & 255 = 3 号槽，否则游标走到 3 就会提前触发。
static_assert(placed_at(TimingWheel::placement(259, 0), 1, 1));
static_assert(placed_at(TimingWheel::placement(259, 6), 0, 3));
// 已过期的 tick 放进游标所在的第 1 层槽位。
static_assert(placed_at(TimingWheel::placement(5, 300), 0, 300 & 255));
// 超出最高层跨度时按最远可表示位置挂入最高层，级联时再按真实到期 tick 放置。
static_assert(placed_at(TimingWheel::placement(TimingWheel::kWheel5Span * 3, 0),
                        4, ((TimingWheel::kWheel5Span - 1) >> 26) & 63));

static_assert(TimingWheel::slot_index(0, 0x1ff) == 0xff);
static_assert(TimingWheel::slot_index(1, 0x1ff) == 1);
static_assert(TimingWheel::slot_index(2, 0x3fff) == 0);
static_assert(TimingWheel::slot_index(3, 0xfffff) == 0);
static_assert(TimingWheel::slot_index(4, 0x3ffffff) == 0);

static_assert(!TimingWheel::is_cascade_tick(0, 0));
static_assert(TimingWheel::is_cascade_tick(0, 256));
static_assert(!TimingWheel::is_cascade_tick(0, 257));
static_assert(TimingWheel::is_cascade_tick(1, 16'384));
static_assert(TimingWheel::is_cascade_tick(2, 1'048'576));
static_assert(TimingWheel::is_cascade_tick(3, 67'108'864));

// 到期 tick 取不早于截止时刻的第一个 tick 边界，只与截止时刻和纪元有关。
static_assert(TimingWheel::deadline_tick(5'000, 5'000, 1'000) == 0);
static_assert(TimingWheel::deadline_tick(4'000, 5'000, 1'000) == 0);
static_assert(TimingWheel::deadline_tick(6'000, 5'000, 1'000) == 1);
static_assert(TimingWheel::deadline_tick(6'001, 5'000, 1'000) == 2);
static_assert(TimingWheel::ceil_ticks(1'000, 1'000) == 1);
static_assert(TimingWheel::ceil_ticks(1'001, 1'000) == 2);

static_assert(galay::kernel::TimingWheelTimerManager::WHEEL5_SPAN ==
              TimingWheel::kWheel5Span);
static_assert(galay::kernel::ThreadSafeTimerManager::WHEEL5_SPAN ==
              TimingWheel::kWheel5Span);

} // namespace

int main()
{
    std::cout << "T207-TimerWheelGeometry PASS\n";
    return 0;
}
