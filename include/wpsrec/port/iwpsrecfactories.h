#pragma once

/**
 * @file iwpsrecfactories.h
 * @brief 工厂接口：依赖倒置的落点。
 * @note 会话层要造"一个视频源 / 编码器 / 封装器"，但它不许 include Qt / FFmpeg 的头；
 *       于是它只声明"我需要能造出这些东西的工厂"，具体实现由组合根（main / app）注入。
 *       这也是单元测试能用 Fake 替换真实后端的原因。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/port/iwpsrecdeviceenumerator.h"
#include "wpsrec/port/iwpsrecencoder.h"
#include "wpsrec/port/iwpsrecmediasource.h"
#include "wpsrec/port/iwpsrecmuxer.h"
#include "wpsrec/port/iwpsrecremuxer.h"
#include "wpsrec/port/iwpsrecsession.h"
#include "wpsrec/port/iwpsrectranscoder.h"

#include <memory>
#include <string_view>

namespace wpsrec::port {

/**
 * @brief 采集源工厂。
 */
class IWpsRecSourceFactory {
public:
    virtual ~IWpsRecSourceFactory() = default;

    IWpsRecSourceFactory(const IWpsRecSourceFactory&) = delete;
    IWpsRecSourceFactory& operator=(const IWpsRecSourceFactory&) = delete;

    /**
     * @brief 创建视频采集源。
     * @param[in] config 视频轨道配置（设备、区域、期望格式）。
     * @return 成功时携带源对象；设备不可用返回 DeviceUnavailable。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecVideoSource>> createVideoSource(
        const config::WpsRecVideoTrackConfig& config) = 0;

    /**
     * @brief 创建音频采集源。
     * @param[in] config 音频轨道配置（设备、是否回环、期望格式）。
     * @return 成功时携带源对象；设备被独占返回 DeviceBusy。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecAudioSource>> createAudioSource(
        const config::WpsRecAudioTrackConfig& config) = 0;

protected:
    IWpsRecSourceFactory() = default;
};

/**
 * @brief 编码器工厂。
 */
class IWpsRecEncoderFactory {
public:
    virtual ~IWpsRecEncoderFactory() = default;

    IWpsRecEncoderFactory(const IWpsRecEncoderFactory&) = delete;
    IWpsRecEncoderFactory& operator=(const IWpsRecEncoderFactory&) = delete;

    /**
     * @brief 创建视频编码器。
     * @param[in] codecId 目标编码，例如 "h264"；传空表示由实现自选（通常硬编优先、软编兜底）。
     * @return 成功时携带编码器对象；不支持该编码返回 NotSupported。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecVideoEncoder>> createVideoEncoder(
        std::string_view codecId) = 0;

    /**
     * @brief 创建音频编码器。
     * @param[in] codecId 目标编码，例如 "aac"；传空表示由实现自选。
     * @return 成功时携带编码器对象；不支持该编码返回 NotSupported。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecAudioEncoder>> createAudioEncoder(
        std::string_view codecId) = 0;

protected:
    IWpsRecEncoderFactory() = default;
};

/**
 * @brief 封装器工厂。
 */
class IWpsRecMuxerFactory {
public:
    virtual ~IWpsRecMuxerFactory() = default;

    IWpsRecMuxerFactory(const IWpsRecMuxerFactory&) = delete;
    IWpsRecMuxerFactory& operator=(const IWpsRecMuxerFactory&) = delete;

    /**
     * @brief 创建封装器。
     * @param[in] config 输出路径与容器选项。
     * @return 成功时携带封装器对象；容器不支持返回 NotSupported。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecMuxer>> createMuxer(
        const WpsRecMuxerConfig& config) = 0;

    /**
     * @brief 创建重封装器：把已存在的文件流拷贝进另一个容器。
     * @return 成功时携带重封装器对象。
     * @note 为什么挂在封装器工厂上而不是后期处理工厂：它只做"换容器"，是封装能力的逆操作，
     *       与剪辑/转码不是一类；而且会话已经持有本工厂，不必为了收尾再给它塞一个依赖。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecRemuxer>> createRemuxer() = 0;

protected:
    IWpsRecMuxerFactory() = default;
};

/**
 * @brief 会话工厂：把上面三个工厂与会话实现装配在一起，对外只给一个 IWpsRecRecordingSession。
 * @note 这是 GUI / CLI 唯一需要持有的工厂。
 */
class IWpsRecSessionFactory {
public:
    virtual ~IWpsRecSessionFactory() = default;

    IWpsRecSessionFactory(const IWpsRecSessionFactory&) = delete;
    IWpsRecSessionFactory& operator=(const IWpsRecSessionFactory&) = delete;

    /**
     * @brief 按配置创建一个录制会话。
     * @param[in] config 完整录制配置。
     * @return 成功时携带会话对象；配置不自洽返回 InvalidArgument。
     * @note 此处不打开设备，设备在 start() 时才被占用。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecRecordingSession>> create(
        const config::WpsRecRecordingConfig& config) = 0;

protected:
    IWpsRecSessionFactory() = default;
};

/**
 * @brief 后期处理工厂。
 */
class IWpsRecPostProcessFactory {
public:
    virtual ~IWpsRecPostProcessFactory() = default;

    IWpsRecPostProcessFactory(const IWpsRecPostProcessFactory&) = delete;
    IWpsRecPostProcessFactory& operator=(const IWpsRecPostProcessFactory&) = delete;

    /**
     * @brief 创建转码器。
     * @return 成功时携带转码器对象。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecTranscoder>> createTranscoder() = 0;

    /**
     * @brief 创建分段拼接器。
     * @return 成功时携带拼接器对象。
     */
    virtual WpsRecResult<std::unique_ptr<IWpsRecSegmentJoiner>> createJoiner() = 0;

protected:
    IWpsRecPostProcessFactory() = default;
};

} // namespace wpsrec::port
