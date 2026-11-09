#include "wpsrec/core/wpsrecresult.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <type_traits>

namespace wpsrec {
namespace {

TEST(StatusTest, DefaultIsOk)
{
    const WpsRecStatus status;
    EXPECT_TRUE(status.ok());
    EXPECT_EQ(status.code(), WpsRecErrorCode::Ok);
    EXPECT_TRUE(status.message().empty());
}

TEST(StatusTest, CarriesCodeAndMessage)
{
    const WpsRecStatus status{WpsRecErrorCode::DeviceBusy, "microphone is in exclusive use"};
    EXPECT_FALSE(status.ok());
    EXPECT_EQ(status.code(), WpsRecErrorCode::DeviceBusy);
    EXPECT_EQ(status.message(), "microphone is in exclusive use");
}

TEST(StatusTest, WithContextOnlyAffectsFailure)
{
    WpsRecStatus failed{WpsRecErrorCode::IoError, "cannot open file"};
    failed.withContext("while writing trailer");
    EXPECT_EQ(failed.message(), "cannot open file | while writing trailer");

    WpsRecStatus good;
    good.withContext("should be ignored");
    EXPECT_TRUE(good.message().empty());
}

TEST(StatusTest, ErrorCodeToStringIsStable)
{
    EXPECT_EQ(toString(WpsRecErrorCode::Ok), "ok");
    EXPECT_EQ(toString(WpsRecErrorCode::FailedPrecondition), "failedPrecondition");
    EXPECT_EQ(toString(WpsRecErrorCode::MuxFailed), "muxFailed");
}

TEST(ResultTest, SuccessHoldsValue)
{
    WpsRecResult<int> result{42};
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(result.value(), 42);
}

TEST(ResultTest, FailureHoldsStatus)
{
    WpsRecResult<int> result{WpsRecStatus{WpsRecErrorCode::Timeout, "device did not respond"}};
    ASSERT_FALSE(result.ok());
    EXPECT_EQ(result.status().code(), WpsRecErrorCode::Timeout);
    EXPECT_EQ(result.status().message(), "device did not respond");
}

TEST(ResultTest, VoidSuccessAndFailure)
{
    const WpsRecResult<void> okResult;
    EXPECT_TRUE(okResult.ok());

    const WpsRecResult<void> badResult{
        WpsRecStatus{WpsRecErrorCode::Cancelled, "user aborted"}};
    EXPECT_FALSE(badResult.ok());
    EXPECT_EQ(badResult.status().code(), WpsRecErrorCode::Cancelled);
}

TEST(ResultTest, SupportsMoveOnlyPayload)
{
    WpsRecResult<std::unique_ptr<int>> result{std::make_unique<int>(7)};
    ASSERT_TRUE(result.ok());
    EXPECT_EQ(*result.value(), 7);
}

TEST(ResultTest, ValueIsNotCopyConstructibleWhenPayloadIsNot)
{
    static_assert(!std::is_copy_constructible_v<WpsRecResult<std::unique_ptr<int>>>);
    SUCCEED();
}

} // namespace
} // namespace wpsrec
