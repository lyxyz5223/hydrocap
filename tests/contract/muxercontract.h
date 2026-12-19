#pragma once

/**
 * @file muxercontract.h
 * @brief 封装器生命周期契约：把接口注释里的 @pre / @post 变成可复用断言。
 *
 * 只检查"状态机与参数校验"，不检查落盘内容——写出来的字节对不对是具体实现自己的事
 * （真实实现另有回读测试）。这样同一套断言可以同时跑在 Fake 与 libavformat 实现上：
 * 谁违反了顺序约束，谁就红。
 */

#include "hydrocap/port/ihydrocapmuxer.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <string_view>

namespace hydrocap::test {

/** @brief 造一个未打开的封装器。 */
using HydrocapMuxerFactoryFn = std::function<std::unique_ptr<port::IHydrocapMuxer>()>;

/**
 * @brief 跑一遍封装器生命周期契约。
 * @param[in] label      实现的名字，失败信息里用它区分是谁红了。
 * @param[in] factory    创建待测封装器。
 * @param[in] outputPath 落盘路径；不产生文件的实现可以忽略它（但契约仍会调用 open）。
 * @note 契约结束时会把被测对象 abort 掉，临时文件由调用方的目录清理负责。
 */
void runMuxerLifecycleContract(std::string_view label, const HydrocapMuxerFactoryFn& factory,
                               const std::filesystem::path& outputPath);

} // namespace hydrocap::test
