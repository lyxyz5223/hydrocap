#pragma once

/**
 * @file hydrocap.h
 * @brief 便捷总入口：入口层（CLI / GUI）只需要 include 这一个头。
 * @note 实现层禁止使用它——按需只 include 自己依赖的那一个接口，避免隐式耦合。
 */

#include "hydrocap/config/hydrocaprecordingconfig.h"
#include "hydrocap/core/hydrocapresult.h"
#include "hydrocap/core/hydrocapstatus.h"
#include "hydrocap/media/hydrocapaudioformat.h"
#include "hydrocap/media/hydrocapaudioframe.h"
#include "hydrocap/media/hydrocapcodecparameters.h"
#include "hydrocap/media/hydrocapencodedpacket.h"
#include "hydrocap/media/hydrocapframebuffer.h"
#include "hydrocap/media/hydrocapmediakind.h"
#include "hydrocap/media/hydrocaptimebase.h"
#include "hydrocap/media/hydrocapvideoformat.h"
#include "hydrocap/media/hydrocapvideoframe.h"
#include "hydrocap/port/ihydrocapclock.h"
#include "hydrocap/port/ihydrocapdeviceenumerator.h"
#include "hydrocap/port/ihydrocapencoder.h"
#include "hydrocap/port/ihydrocapfactories.h"
#include "hydrocap/port/ihydrocapframesink.h"
#include "hydrocap/port/ihydrocaplogger.h"
#include "hydrocap/port/ihydrocapmediaprocessor.h"
#include "hydrocap/port/ihydrocapmediasource.h"
#include "hydrocap/port/ihydrocapmuxer.h"
#include "hydrocap/port/ihydrocapsession.h"
#include "hydrocap/port/ihydrocaptranscoder.h"
