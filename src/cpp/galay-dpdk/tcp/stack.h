/** @file stack.h
 *  @brief 确定性的每线程 IPv4 TCP 协议核心。
 *  @author galay-dpdk
 *  @version 1.0
 *  @details 输入为 TCP 段和单调毫秒时钟，输出为段和应用事件。
 */
#ifndef GALAY_DPDK_TCP_STACK_H
#define GALAY_DPDK_TCP_STACK_H

#include "listener.h"
#include "state.h"

#include <concepts>
#include <unordered_map>
#include <variant>

namespace galay::dpdk::tcp {

/** @brief 协议核心向应用交付的连接事件。
 *  - kConnected：握手完成，可以发送应用数据。
 *  - kData：有新的按序数据可读。
 *  - kWritable：累计 ACK 释放了发送缓冲空间。
 *  - kPeerClosed：已按序收到对端 FIN，不再有后续数据。
 *  - kClosed：连接正常关闭，控制块已移除。
 *  - kError：连接因重置或超时被移除，原因见 TcpEvent::error。
 */
enum class TcpEventType : uint8_t { kConnected, kData, kWritable, kPeerClosed, kClosed, kError };

/// @brief 一条连接事件；关闭和错误通知所携带的句柄仅用于标识，不能继续操作连接。
struct TcpEvent {
    TcpEventType type;
    ConnectionId connection;
    /// @brief kData 事件的载荷；需要跨回调保留时应移动或复制此对象，而非只保存 bytes()。
    TcpPayload data{};
    /// @brief 仅在 kError 事件中携带错误原因。
    TcpErrorCode error = TcpErrorCode::kNone;
};

/// @brief drain 的输出契约：on_segment 接收出站段，on_event 接收应用事件。
template <typename Sink>
concept EventSink = requires(Sink& sink, TcpSegment segment, TcpEvent event) {
    { sink.on_segment(std::move(segment)) } -> std::same_as<void>;
    { sink.on_event(std::move(event)) } -> std::same_as<void>;
};

/// @brief 单队列 TCP 核心的本地地址、容量上限、定时与选项协商配置。
struct TcpConfig {
    /// @brief 本队列接收的本地 IPv4 单播地址。
    Ipv4Address address{};
    /// @brief 初始序号与流表散列所用的密钥；必须由调用方提供非全零值。
    std::array<uint64_t, 2> isn_secret{};
    /// @brief IPv4 层 MTU（字节），不含 Ethernet 头。
    uint16_t mtu = 1500;
    /// @brief 每连接的接收窗口容量（字节）；未协商窗口缩放时最多使用 65535 字节。
    uint32_t receive_capacity = 262144;
    /// @brief 每连接已接受但尚未累计确认的发送数据上限（字节）。
    uint32_t send_capacity = 262144;
    /// @brief 活跃连接上限，包含半开连接；TIME_WAIT 另有等量上限。
    uint32_t max_connections = 1024;
    /// @brief 每连接可暂存的乱序片段数上限。
    uint16_t max_fragments = 128;
    /// @brief 定时轮的槽数，不限制单个定时器的最长等待时间。
    uint16_t timer_slots = 1000;
    /// @brief 定时轮每个刻度的毫秒数。
    uint16_t timer_precision_ms = 1;
    /// @brief 尚无 RTT 样本时使用的初始重传超时（毫秒）。
    uint32_t initial_rto_ms = 1000;
    /// @brief RTT 估算所得重传超时的下限（毫秒），不得大于初始值。
    uint32_t min_rto_ms = 200;
    /// @brief 延迟 ACK 的最长等待时间（毫秒）；0 表示立即应答。
    uint32_t delayed_ack_ms = 40;
    /// @brief TIME_WAIT 的保留时间（毫秒）。
    uint32_t time_wait_ms = 60000;
    /// @brief 本端 FIN 已获确认后，等待对端 FIN 的超时（毫秒）。
    uint32_t fin_wait_ms = 60000;
    /// @brief 发出首次保活探测前的空闲时间（毫秒）；0 关闭保活。
    uint32_t keepalive_idle_ms = 0;
    /// @brief 后续保活探测间隔（毫秒）。
    uint32_t keepalive_interval_ms = 75000;
    /// @brief 关闭无响应连接前发送的保活探测次数上限。
    uint8_t keepalive_probes = 9;
    /// @brief 无新的累计确认时，允许的连续超时重传次数。
    uint8_t retransmission_limit = 8;
    /// @brief 是否提出并协商窗口缩放；关闭时 receive_capacity 不得超过 65535。
    bool window_scale = true;
    /// @brief 是否协商 TCP 时间戳。
    bool timestamps = true;
    /// @brief 是否协商选择确认（SACK）。
    bool sack = true;
    /// @brief 是否启用 Nagle 合并小块数据，减少有未确认数据时发送的小段。
    bool nagle = true;
};

/** @brief 与 DPDK 无关的单线程 TCP 状态机。
 *  @details 调用方驱动输入和时钟，并通过 drain 取出段及事件；所有操作由所属队列线程串行执行。
 */
class TcpStack {
public:
    /** @brief 验证配置并创建空连接表与定时轮。
     *  @param config 本队列的地址、容量、定时和选项设置。
     *  @param now_ms 起始单调毫秒时间，与后续 advance 使用同一时间基准。
     *  @return 成功返回 TCP 核心，配置不合法时返回 kInvalidConfig。
     */
    static std::expected<TcpStack, TcpErrorCode> create(const TcpConfig& config, uint64_t now_ms = 0);
    /// @brief 移动连接表、定时轮和待交付动作；不能在栈操作或回调执行期间移动。
    TcpStack(TcpStack&&) noexcept = default;
    /// @brief 禁止通过赋值替换已有 TCP 核心及其连接状态。
    TcpStack& operator=(TcpStack&&) = delete;

    /// @brief 借用创建时采用的本地配置。
    const TcpConfig& config() const noexcept { return m_config; }
    /// @brief 注册本队列的监听端口；零端口、零 backlog 或占用的本地端口会被拒绝。
    std::expected<void, TcpErrorCode> listen(TcpListener listener);
    /// @brief 停止接收该端口的新连接；没有监听或仍有半开连接时返回 false。
    bool unlisten(uint16_t port) noexcept;
    /// @brief 检查源端口非零、未监听且目标四元组未被占用；此检查不保留端口。
    bool port_available(Ipv4Address remote, uint16_t remote_port, uint16_t local_port) const noexcept;
    /** @brief 以指定本地源端口启动主动握手，将 SYN 放入输出队列。
     *  @return 成功返回连接句柄，失败返回地址、端口占用或连接容量错误。
     *  @note 返回句柄不表示已建立；应用应等到 kConnected 后再发送数据。
     */
    std::expected<ConnectionId, TcpErrorCode> connect(Ipv4Address remote, uint16_t remote_port, uint16_t local_port);
    /// @brief 写入借用的字节，只复制已接受的前缀；返回值与 TcpPayload 重载相同。
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, std::span<const std::byte> bytes);
    /** @brief 将可容纳的前缀排入发送缓冲；自有载荷保留引用，借用载荷会复制。
     *  @return 接受的字节数（可能小于输入）；非空输入无空间时返回 kWouldBlock。
     *  @note 被接受不表示已经发出或到达对端；等待 kWritable 后再尝试发送剩余数据。
     */
    std::expected<size_t, TcpErrorCode> send(ConnectionId id, const TcpPayload& bytes);
    /** @brief 归还已交付的接收窗口额度；必要时排入更新窗口的 ACK。
     *  @return 成功返回空值；连接不存在或 length 超过未消费的交付字节数时返回错误。
     *  @note 只更新窗口，不释放应用持有的 TcpPayload 引用。
     */
    std::expected<void, TcpErrorCode> consume(ConnectionId id, size_t length);
    /// @brief 停止新增发送，待缓冲数据发出后发送 FIN；读方向仍可收数据。
    std::expected<void, TcpErrorCode> shutdown_write(ConnectionId id);
    /// @brief 中止非 TIME_WAIT 连接并产生 kError；SYN_SENT 以外的状态还会排入 RST。
    std::expected<void, TcpErrorCode> reset(ConnectionId id);

    /// @brief 输入已解析的 TCP 段（flow 为本地视角）；需保留的借用载荷会复制，输出由 drain 交付。
    void input(TcpSegment segment);
    /// @brief 以单调毫秒时间推进并处理到期定时器；不晚于当前时刻的输入忽略。
    void advance(uint64_t now_ms);

    /// @brief 返回连接表项数，包含握手中及 TIME_WAIT 的连接。
    size_t connection_count() const noexcept { return m_connections.size(); }
    /// @brief 返回连接状态快照；句柄过期或连接已被移除时为空。
    std::optional<ConnectionInfo> connection_info(ConnectionId id) const noexcept;

    /** @brief 按入队顺序将出站段和事件移交给 sink。
     *  @details 回调可在同一线程调用栈接口；新产生的输出由本次 drain 继续处理，递归 drain 无操作。
     */
    template <EventSink Sink>
    void drain(Sink& sink) {
        if (m_draining) {
            return;
        }
        m_draining = true;
        for (size_t index = 0; index < m_actions.size(); ++index) {
            auto action = std::move(m_actions[index]);
            if (auto* segment = std::get_if<TcpSegment>(&action)) {
                sink.on_segment(std::move(*segment));
            } else if (auto* event = std::get_if<TcpEvent>(&action)) {
                sink.on_event(std::move(*event));
            }
        }
        m_actions.clear();
        m_draining = false;
    }

private:
    static constexpr uint32_t kMaxRto = 60000;
    static bool is_unicast(Ipv4Address address) noexcept { return address[0] != 0 && address[0] < 224; }
    static bool can_send(TcpState state) noexcept {
        return state == TcpState::kEstablished || state == TcpState::kCloseWait;
    }

    struct ListenerState {
        uint32_t backlog;
        uint32_t half_open = 0;
    };
    struct FlowHash {
        std::array<uint64_t, 2> secret;
        /// @brief 对保留本地与远端角色的四元组计算带密钥的连接表散列。
        size_t operator()(const TcpFlow& flow) const noexcept;
    };

    using Control = detail::TcpControlBlock;
    using Action = std::variant<TcpSegment, TcpEvent>;

    /// @brief 使用已验证的配置初始化时间基准、定时轮和空连接表。
    TcpStack(const TcpConfig& config, uint64_t now_ms);
    /// @brief 为未占用的四元组创建控制块，并分配新代次和初始发送序号。
    Control& add_connection(const TcpFlow& flow);
    /// @brief 根据四元组及代次取得可写控制块；句柄已失效时返回空指针。
    Control* find(ConnectionId id) noexcept;
    /// @brief 根据四元组及代次取得只读控制块；句柄已失效时返回空指针。
    const Control* find(ConnectionId id) const noexcept;
    /// @brief 注销定时器并移除连接，输出关闭或错误事件；原控制块引用随即失效。
    void remove(Control& connection, TcpErrorCode error = TcpErrorCode::kNone);
    /// @brief 将携带连接句柄的事件和可选载荷追加到输出队列，不同步回调应用。
    void event(Control& connection, TcpEventType type, TcpPayload payload = {}, TcpErrorCode error = TcpErrorCode::kNone);
    /// @brief 按当前连接状态构造并排入段；带 ACK 的非 RST 段会更新已通告的接收状态。
    void emit(Control& connection, uint32_t sequence, TcpFlags flags, const TcpPayload& payload = {});
    /// @brief 以当前发送序号和接收进度排入纯 ACK，不占用发送序号。
    void send_ack(Control& connection);
    /// @brief 根据入站段构造无连接 RST 响应；不响应其他 RST。
    void send_reset(const TcpSegment& segment);
    /// @brief 发出占用序号的段，保留载荷用于重传并启动尚未挂起的重传计时。
    void send_tracked(Control& connection, TcpFlags flags, TcpPayload payload = {});
    /// @brief 重发最早的在途段；select_unsacked 为 true 时跳过已被 SACK 覆盖的段。
    void retransmit(Control& connection, bool select_unsacked);
    /// @brief 重发在途段的指定序号区间，不改动重传定时器。
    void retransmit(Control& connection, detail::TcpTransmission& sent, uint32_t sequence, uint32_t length);
    /// @brief 返回尚可接收的字节数，不进行线路窗口字段的缩放。
    uint32_t receive_window(const Control& connection) const noexcept;
    /// @brief 由流密钥散列、当前时钟和连接代次派生 32 位初始发送序号。
    uint32_t initial_sequence(const TcpFlow& flow) const noexcept;
    /// @brief 根据对端 SYN 初始化接收进度、发送窗口与双方支持的选项。
    void negotiate(Control& connection, const TcpSegment& segment);
    /// @brief 完成握手，释放被动连接的半开名额并向应用报告连接建立。
    void established(Control& connection);
    /// @brief 处理无控制块的入站段，仅在有监听且未超出容量时接收新 SYN。
    void receive_new_connection(const TcpSegment& segment);
    /// @brief 处理主动握手期间的响应，包括复位和双方同时主动打开。
    void receive_syn_sent(Control& connection, const TcpSegment& segment);
    /** @brief 处理累计 ACK、选择确认和发送窗口，推进拥塞及关闭状态。
     *  @return 可继续处理该段时返回 true；ACK 超前或连接已移除时返回 false。
     */
    bool acknowledge(Control& connection, const TcpSegment& segment);
    /// @brief 检查段序号与接收窗口是否相容，单独处理零长度段和零窗口。
    bool acceptable(const Control& connection, const TcpSegment& segment) const noexcept;
    /// @brief 裁剪并接收段内数据，缓存乱序片段，按序交付数据和 FIN。
    void receive_data(Control& connection, TcpSegment& segment);
    /// @brief 消费已经到达接收队首的 FIN，推进半关闭状态并报告对端关闭。
    void receive_fin(Control& connection);
    /// @brief 将按序载荷排为数据事件；纯借用载荷须在交付前复制。
    void deliver(Control& connection, TcpPayload payload);
    /// @brief 在对端窗口和拥塞窗口内先补发超时段，再发送新数据及 FIN；零窗口时安排探测。
    void pump(Control& connection);
    /// @brief 将连接的定时节点挂到最近的截止时间；没有截止时间时取消挂载。
    void refresh_timer(Control& connection);
    /// @brief 执行该连接已到期的操作；未关闭时按剩余的截止时间重新挂载。
    void handle_timeout(Control& connection);
    /// @brief 转入 TIME_WAIT，仅保留该状态的关闭定时，等待迟到的 FIN。
    void enter_time_wait(Control& connection);
    /// @brief 使用毫秒 RTT 样本更新平滑值和偏差。
    void update_rtt(Control& connection, uint64_t elapsed);
    /// @brief 根据现有 RTT 估算未退避的 RTO；无样本时使用初始值。
    uint32_t estimate_rto(const Control& connection) const noexcept;
    /// @brief 标记被有效 SACK 块完整覆盖的在途数据段，返回是否新增标记。
    bool update_sack(Control& connection, const TcpSegment& segment);

    TcpConfig m_config;
    uint64_t m_now;
    uint64_t m_generation = 0;
    detail::TimerWheel m_timers;
    std::unordered_map<TcpFlow, Control, FlowHash> m_connections;
    size_t m_time_wait = 0;
    std::unordered_map<uint16_t, ListenerState> m_listeners;
    std::vector<Action> m_actions;
    std::vector<void*> m_due;
    bool m_draining = false;
};

} // namespace galay::dpdk::tcp

#endif
