#pragma once

/**
 * @file wpsrec.h
 * @brief 便捷总入口：入口层（CLI / GUI）只需要 include 这一个头。
 * @note 实现层禁止使用它——按需只 include 自己依赖的那一个接口，避免隐式耦合。
 */

#include "wpsrec/config/wpsrecrecordingconfig.h"
#include "wpsrec/core/wpsrecresult.h"
#include "wpsrec/core/wpsrecstatus.h"
#include "wpsrec/media/wpsrecaudioformat.h"
#include "wpsrec/media/wpsrecaudioframe.h"
#include "wpsrec/media/wpsreccodecparameters.h"
#include "wpsrec/media/wpsrecencodedpacket.h"
#include "wpsrec/media/wpsrecframebuffer.h"
#include "wpsrec/media/wpsrecmediakind.h"
#include "wpsrec/media/wpsrectimebase.h"
#include "wpsrec/media/wpsrecvideoformat.h"
#include "wpsrec/media/wpsrecvideoframe.h"
#include "wpsrec/port/iwpsrecclock.h"
#include "wpsrec/port/iwpsrecdeviceenumerator.h"
#include "wpsrec/port/iwpsrecencoder.h"
#include "wpsrec/port/iwpsrecfactories.h"
#include "wpsrec/port/iwpsrecframesink.h"
#include "wpsrec/port/iwpsreclogger.h"
#include "wpsrec/port/iwpsrecmediaprocessor.h"
#include "wpsrec/port/iwpsrecmediasource.h"
#include "wpsrec/port/iwpsrecmuxer.h"
#include "wpsrec/port/iwpsrecsession.h"
#include "wpsrec/port/iwpsrectranscoder.h"
