#pragma once

/**
 * @file hydrocapstatus.h
 * @brief 错误码与状态值：全工程唯一的"失败"表达方式。
 * @note 模块边界之间不抛异常，也不返回裸 bool（bool 无法说明失败原因）。
 */

#include <string>
#include <string_view>
#include <utility>

namespace hydrocap {

/**
 * @brief 错误分类。
 * @note 新增取值必须同时更新 toString()，否则日志与 CLI --json 会退化成 "unknown"。
 */
enum class HydrocapErrorCode : int {
    Ok = 0,              /**< 成功，无错误。 */
    InvalidArgument,     /**< 参数不合法（越界、空值、格式不支持）。 */
    NotSupported,        /**< 当前实现或当前平台不具备该能力。 */
    FailedPrecondition,  /**< 调用顺序错误（未 open 就 encode 等）。 */
    AlreadyExists,       /**< 重复初始化（重复 open、重复 addStream）。 */
    DeviceUnavailable,   /**< 设备不存在，或被拔掉。 */
    DeviceBusy,          /**< 设备被其它进程独占。 */
    PermissionDenied,    /**< 权限不足（含未通过 UAC 提权）。 */
    EncodeFailed,        /**< 编码器内部错误。 */
    MuxFailed,           /**< 封装或写容器错误。 */
    IoError,             /**< 磁盘、路径、权限导致的 I/O 错误。 */
    Timeout,             /**< 等待设备或下游超时。 */
    Cancelled,           /**< 被调用方或用户取消。 */
    Internal,            /**< 不应发生的内部一致性问题（实现 bug）。 */
};

/**
 * @brief 错误码转换成稳定字符串。
 * @param[in] code 待转换的错误码。
 * @return 指向静态存储期的字符串视图。
 * @note 日志、CLI --json 与进程退出码映射都依赖这些取值，因此不允许随意改名。
 */
constexpr std::string_view toString(HydrocapErrorCode code) noexcept
{
    switch (code) {
    case HydrocapErrorCode::Ok: return "ok";
    case HydrocapErrorCode::InvalidArgument: return "invalidArgument";
    case HydrocapErrorCode::NotSupported: return "notSupported";
    case HydrocapErrorCode::FailedPrecondition: return "failedPrecondition";
    case HydrocapErrorCode::AlreadyExists: return "alreadyExists";
    case HydrocapErrorCode::DeviceUnavailable: return "deviceUnavailable";
    case HydrocapErrorCode::DeviceBusy: return "deviceBusy";
    case HydrocapErrorCode::PermissionDenied: return "permissionDenied";
    case HydrocapErrorCode::EncodeFailed: return "encodeFailed";
    case HydrocapErrorCode::MuxFailed: return "muxFailed";
    case HydrocapErrorCode::IoError: return "ioError";
    case HydrocapErrorCode::Timeout: return "timeout";
    case HydrocapErrorCode::Cancelled: return "cancelled";
    case HydrocapErrorCode::Internal: return "internal";
    }
    return "unknown";
}

/**
 * @brief 操作结果：可拷贝的小对象，携带错误码与一句人类可读的说明。
 * @note message() 只用于日志与用户提示，**不得**参与分支判断——分支一律看 code()。
 */
class HydrocapStatus final {
public:
    /**
     * @brief 构造"成功"状态。
     * @post Ok() == true 且 code() == HydrocapErrorCode::Ok。
     */
    HydrocapStatus() noexcept = default;

    /**
     * @brief 构造指定错误码的状态。
     * @param[in] code    错误码。
     * @param[in] message 附加说明，可为空。
     * @post Ok() == (code == HydrocapErrorCode::Ok)。
     */
    HydrocapStatus(HydrocapErrorCode code, std::string message = {})
        : m_code(code)
        , m_message(std::move(message))
    {
    }

    /**
     * @brief 判断是否成功。
     * @return true 表示 code() == HydrocapErrorCode::Ok。
     */
    [[nodiscard]] bool ok() const noexcept { return m_code == HydrocapErrorCode::Ok; }

    /**
     * @brief 布尔上下文转换，语义等价于 Ok()。
     * @return true 表示成功。
     */
    [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

    /**
     * @brief 取错误码。
     * @return 构造时传入的错误码。
     */
    [[nodiscard]] HydrocapErrorCode code() const noexcept { return m_code; }

    /**
     * @brief 取错误说明。
     * @return 指向对象内部字符串的视图，生命周期与对象一致；成功时为空。
     */
    [[nodiscard]] std::string_view message() const noexcept { return m_message; }

    /**
     * @brief 失败时追加一段上下文，成功时原样返回。
     * @param[in] context 上游补充的上下文，例如 "while writing trailer"。
     * @return 自身引用，便于链式上报。
     * @post 失败时 message() 变为 "原说明 | context"；成功时 message() 保持不变。
     */
    HydrocapStatus& withContext(std::string_view context)
    {
        if (!ok()) {
            if (!m_message.empty()) {
                m_message.append(" | ");
            }
            m_message.append(context);
        }
        return *this;
    }

private:
    HydrocapErrorCode m_code = HydrocapErrorCode::Ok;
    std::string m_message;
};

/**
 * @brief 判断状态是否为失败。
 * @param[in] status 待判断的状态。
 * @return true 表示失败。
 */
[[nodiscard]] inline bool failed(const HydrocapStatus& status) noexcept { return !status.ok(); }

/**
 * @brief 判断状态是否为成功。
 * @param[in] status 待判断的状态。
 * @return true 表示成功。
 */
[[nodiscard]] inline bool succeeded(const HydrocapStatus& status) noexcept { return status.ok(); }

} // namespace hydrocap
