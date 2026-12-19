#pragma once

/**
 * @file audioencodercontract.h
 * @brief 音频编码器"契约测试"的可复用入口。
 *
 * 与 videoencodercontract 同一套思路：断言写在实现之外，谁接入谁被执行。
 *   1) tests/fake/fakeencoders.h   —— 现在（保证接口语义自洽）
 *   2) libavcodec AAC 实现          —— S5
 *
 * 与视频契约的关键差异：音频的输入与输出**不是一一对应的**。
 *   * 编码器要按自己的帧长（AAC 是 1024 采样）重新切分，一段输入可能拆成多段、
 *     也可能一段都不够、要等下一段凑满；
 *   * 采样率与声道还可能被重采样/缩混，所以"包数相等"和"采样数相等"都不能断言。
 * 因此这里钉的语义是：**时长不丢**——冲刷之后，输出的总时长必须与输入总时长相当，
 * 且 pts 单调、首包落在输入时间轴上。
 */

#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/port/ihydrocapencoder.h"

#include <functional>
#include <memory>
#include <string>

namespace hydrocap::test {

/** @brief 创建一台待测音频编码器的工厂函数。 */
using HydrocapAudioEncoderFactory = std::function<std::unique_ptr<port::IHydrocapAudioEncoder>()>;

/**
 * @brief 对一台音频编码器执行全部契约断言。
 * @param[in] label   实现名，断言失败时用于区分是哪一家违规。
 * @param[in] factory 每次调用都应返回一台全新的编码器。
 * @param[in] format  用于测试的输入格式（交错 PCM），必须合法。
 * @note 断言失败即测试失败；该函数本身不返回状态。
 */
void runAudioEncoderContract(const std::string& label,
                             const HydrocapAudioEncoderFactory& factory,
                             const media::HydrocapAudioFormat& format);

} // namespace hydrocap::test
