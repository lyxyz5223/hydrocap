#include "hydrocap/core/hydrocapresult.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <type_traits>

namespace hydrocap {
namespace {

TEST(StatusTest, DefaultIsOk)
{
    const HydrocapStatus status;
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(status.code(), HydrocapErrorCode::Ok);
    EXPECT_TRUE(status.message().empty());
}

TEST(StatusTest, CarriesCodeAndMessage)
{
    const HydrocapStatus status{HydrocapErrorCode::DeviceBusy, "microphone is in exclusive use"};
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), HydrocapErrorCode::DeviceBusy);
    EXPECT_EQ(status.message(), "microphone is in exclusive use");
}

TEST(StatusTest, WithContextOnlyAffectsFailure)
{
    HydrocapStatus failed{HydrocapErrorCode::IoError, "cannot open file"};
    failed.withContext("while writing trailer");
    EXPECT_EQ(failed.message(), "cannot open file | while writing trailer");

    HydrocapStatus good;
    good.withContext("should be ignored");
    EXPECT_TRUE(good.message().empty());
}

TEST(StatusTest, ErrorCodeToStringIsStable)
{
    EXPECT_EQ(toString(HydrocapErrorCode::Ok), "ok");
    EXPECT_EQ(toString(HydrocapErrorCode::FailedPrecondition), "failedPrecondition");
    EXPECT_EQ(toString(HydrocapErrorCode::MuxFailed), "muxFailed");
}

TEST(ResultTest, SuccessHoldsValue)
{
    HydrocapResult<int> result{42};
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value(), 42);
}

TEST(ResultTest, FailureHoldsStatus)
{
    HydrocapResult<int> result{HydrocapStatus{HydrocapErrorCode::Timeout, "device did not respond"}};
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), HydrocapErrorCode::Timeout);
    EXPECT_EQ(result.status().message(), "device did not respond");
}

TEST(ResultTest, VoidSuccessAndFailure)
{
    const HydrocapResult<void> okResult;
    EXPECT_TRUE(okResult.ok());

    const HydrocapResult<void> badResult{
        HydrocapStatus{HydrocapErrorCode::Cancelled, "user aborted"}};
    EXPECT_FALSE(badResult.ok());
    EXPECT_EQ(badResult.status().code(), HydrocapErrorCode::Cancelled);
}

TEST(ResultTest, SupportsMoveOnlyPayload)
{
    HydrocapResult<std::unique_ptr<int>> result{std::make_unique<int>(7)};
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(*result.value(), 7);
}

TEST(ResultTest, ValueIsNotCopyConstructibleWhenPayloadIsNot)
{
    static_assert(!std::is_copy_constructible_v<HydrocapResult<std::unique_ptr<int>>>);
    SUCCEED();
}

} // namespace
} // namespace hydrocap
