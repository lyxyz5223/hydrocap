#pragma once

/**
 * @file videoencodercontract.h
 * @brief 编码器"契约测试"的可复用入口。
 *
 * 同一套断言会被三种实现反复执行：
 *   1) tests/fake/fakeencoders.h       —— 现在（保证接口语义自洽）
 *   2) libavcodec 软编实现             —— 后续
 *   3) 硬件编码器（NVENC / QSV）实现   —— 后续
 *
 * 好处是：真实实现一接入，不用重新设计测试，只要把工厂换掉。
 * 这也正是"调用方不需要读实现"的前提——语义被测试钉住了。
 */

#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/port/ihydrocapencoder.h"

#include <functional>
#include <memory>
#include <string>

namespace hydrocap::test {

/** @brief 创建一台待测视频编码器的工厂函数。 */
using HydrocapVideoEncoderFactory = std::function<std::unique_ptr<port::IHydrocapVideoEncoder>()>;

/**
 * @brief 对一台视频编码器执行全部契约断言。
 * @param[in] label   实现名，断言失败时用于区分是哪一家违规。
 * @param[in] factory 每次调用都应返回一台全新的编码器。
 * @param[in] format  用于测试的格式，必须合法。
 * @note 断言失败即测试失败；该函数本身不返回状态。
 */
void runVideoEncoderContract(const std::string& label,
                                const HydrocapVideoEncoderFactory& factory,
                                const media::HydrocapVideoFormat& format);

} // namespace hydrocap::test
