#include "gui/hydrocaplogging.h"
#include "gui/hydrocapprocessorchain.h"
#include "hydrocap/media/hydrocapvideoframe.h"

#include <QDebug>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QScopeGuard>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <atomic>
#include <string>
#include <thread>

namespace hydrocap::gui {
namespace {

void previousHandler(QtMsgType, const QMessageLogContext&, const QString&) {}

// 保存测试开始前生效的全局 Qt 消息处理器，作用域结束（包括断言失败提前返回）时恢复。
// 必须在 HydrocapLogging 之前构造：日志桥析构时恢复的是构造它之前安装的处理器。
class ScopedMessageHandler final {
public:
    explicit ScopedMessageHandler(QtMessageHandler handler) noexcept
        : m_previous(qInstallMessageHandler(handler))
    {
    }
    ~ScopedMessageHandler() { qInstallMessageHandler(m_previous); }
    ScopedMessageHandler(const ScopedMessageHandler&) = delete;
    ScopedMessageHandler& operator=(const ScopedMessageHandler&) = delete;

private:
    QtMessageHandler m_previous;
};

std::atomic<int> g_countingPreviousCalls{0};

void countingPreviousHandler(QtMsgType, const QMessageLogContext&, const QString&)
{
    g_countingPreviousCalls.fetch_add(1, std::memory_order_relaxed);
}

std::atomic<int> g_recursiveOuterCalls{0};
std::atomic<int> g_recursiveInnerCalls{0};

void recursivePreviousHandler(QtMsgType, const QMessageLogContext&, const QString& message)
{
    if (message.contains(QStringLiteral("上一处理器外层消息"))) {
        g_recursiveOuterCalls.fetch_add(1, std::memory_order_relaxed);
        // previous 自己处理消息时又发出一条 Qt 消息；日志桥的递归保护必须把它交还给
        // previous，而不是直接吞掉。
        QMessageLogger("src/gui/previous.cpp", 9, "recursivePreviousHandler", "previous.inner")
            .warning().noquote() << QStringLiteral("上一处理器嵌套消息");
    } else if (message.contains(QStringLiteral("上一处理器嵌套消息"))) {
        g_recursiveInnerCalls.fetch_add(1, std::memory_order_relaxed);
    }
}

TEST(GuiLoggingTest, BridgesQtMessagesAndDrainsBeforeRestoringThePreviousHandler)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const ScopedMessageHandler installed(previousHandler);
    QString path;
    {
        HydrocapLogging logging(temporary.filePath(QStringLiteral("中文目录")));
        path = logging.logPath();
        std::thread producer([] {
            QMessageLogger("src/gui/editor.cpp", 42, "exportClip", "editor.export")
                .warning().noquote() << QStringLiteral("导出失败:") << 1234;
        });
        producer.join();
        qCritical().noquote() << QStringLiteral("保留最后一条消息");
    }
    // qInstallMessageHandler 返回的是调用前生效的处理器，而不是本次传入的处理器。
    // HydrocapLogging 析构后应恢复成测试在它之前安装的 previousHandler。
    EXPECT_EQ(qInstallMessageHandler(previousHandler), &previousHandler);
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    const auto text = QString::fromUtf8(log.readAll());
    EXPECT_TRUE(text.contains(QStringLiteral("启动 hydrocap PID=")));
    EXPECT_TRUE(text.contains(QStringLiteral("editor.export")));
    EXPECT_TRUE(text.contains(QStringLiteral("editor.cpp:42")));
    EXPECT_TRUE(text.contains(QStringLiteral("导出失败: 1234")));
    EXPECT_TRUE(text.contains(QStringLiteral("保留最后一条消息")));
    EXPECT_TRUE(text.contains(QStringLiteral("进程正常退出")));
}

TEST(GuiLoggingTest, RecordingChainReportsEachStageInOrderWhenProfilingIsEnabled)
{
    class Sink final : public port::IHydrocapVideoFrameSink {
    public:
        HydrocapStatus onVideoFrame(const media::HydrocapVideoFrame&) override { return {}; }
    } sink;

    const auto previousProfile = qgetenv("HYDROCAP_PROFILE");
    const auto restoreProfile = qScopeGuard([&] {
        if (previousProfile.isNull()) {
            qunsetenv("HYDROCAP_PROFILE");
        } else {
            qputenv("HYDROCAP_PROFILE", previousProfile);
        }
    });
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    QString path;
    {
        HydrocapLogging logging(temporary.path());
        path = logging.logPath();
        const auto tap = std::make_shared<HydrocapFrameTap>();
        const media::HydrocapVideoFrame frame({}, {}, nullptr, {}, 0);
        ASSERT_TRUE(qunsetenv("HYDROCAP_PROFILE"));
        HydrocapVideoProcessorChain disabled({tap});
        ASSERT_TRUE(disabled.process(frame, sink).ok());
        disabled.reportProfile();

        ASSERT_TRUE(qputenv("HYDROCAP_PROFILE", "1"));
        HydrocapVideoProcessorChain enabled({tap, tap});
        ASSERT_TRUE(enabled.process(frame, sink).ok());
        enabled.reportProfile();
        enabled.reportProfile();
    }
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    const auto text = log.readAll();
    EXPECT_EQ(text.count("[profile.recording-chain]"), 3);
    EXPECT_TRUE(text.contains("stages=frame-tap -> frame-tap"));
    const auto first = text.indexOf("stage=0 name=frame-tap calls=1 self_avg_ms=");
    const auto second = text.indexOf("stage=1 name=frame-tap calls=1 self_avg_ms=");
    EXPECT_GE(first, 0);
    EXPECT_GT(second, first);
}

TEST(GuiLoggingTest, SanitizesQtCategoriesAndKeepsValidNamesStable)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const ScopedMessageHandler installed(previousHandler);
    QString path;
    {
        HydrocapLogging logging(temporary.path());
        path = logging.logPath();
        QMessageLogger("src/gui/editor.cpp", 11, "exportClip", "editor.export")
            .warning().noquote() << QStringLiteral("有效分类探针");
        QMessageLogger("src/gui/editor.cpp", 12, "exportClip", "evil\ncategory]forged")
            .warning().noquote() << QStringLiteral("分类注入探针");
        const std::string longName(160, 'a');
        QMessageLogger("src/gui/editor.cpp", 13, "exportClip", longName.c_str())
            .warning().noquote() << QStringLiteral("长分类探针");
        QMessageLogger("src/gui/editor.cpp", 14, "exportClip", "")
            .warning().noquote() << QStringLiteral("空分类探针");
        QMessageLogger("src/gui/editor.cpp", 15, "exportClip", "default")
            .warning().noquote() << QStringLiteral("默认分类探针");
    }
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(log.readAll());
    // 正常分类名原样保留。
    EXPECT_TRUE(text.contains(QStringLiteral("[editor.export] editor.cpp:11 有效分类探针")));
    // 换行和 ']' 都变成 '?'，分类字段不能提前闭合或伪造新行。
    EXPECT_TRUE(text.contains(QStringLiteral("[evil?category?forged] editor.cpp:12 分类注入探针")));
    EXPECT_FALSE(text.contains(QStringLiteral("[evil\ncategory]forged]")));
    // 超长分类只留 96 个字符。
    EXPECT_TRUE(text.contains(QStringLiteral("[") + QString(96, QLatin1Char('a'))
                             + QStringLiteral("] editor.cpp:13 长分类探针")));
    EXPECT_FALSE(text.contains(QString(97, QLatin1Char('a'))));
    // 空分类名与 "default" 回退到 "qt"。
    EXPECT_TRUE(text.contains(QStringLiteral("[qt] editor.cpp:14 空分类探针")));
    EXPECT_TRUE(text.contains(QStringLiteral("[qt] editor.cpp:15 默认分类探针")));
}

TEST(GuiLoggingTest, RecursiveQtMessagesBypassHandlerWithoutDuplicatingUnifiedLog)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const ScopedMessageHandler installed(recursivePreviousHandler);
    g_recursiveOuterCalls.store(0, std::memory_order_relaxed);
    g_recursiveInnerCalls.store(0, std::memory_order_relaxed);
    QString path;
    {
        HydrocapLogging logging(temporary.path());
        path = logging.logPath();
        QMessageLogger("src/gui/editor.cpp", 31, "exportClip", "editor.recursion")
            .warning().noquote() << QStringLiteral("上一处理器外层消息");
        EXPECT_EQ(g_recursiveOuterCalls.load(std::memory_order_relaxed), 1);
        // Qt 6.7 的 qt_message_print 自带线程局部 msgHandlerGrabbed：处理器重入时
        // 它直接写 stderr，不再调用已安装的处理器。因此 previous 自己发出的嵌套消息
        // 根本到不了本日志桥（这里是 0），不可能靠递归分支"转发给 previous"截获。
        EXPECT_EQ(g_recursiveInnerCalls.load(std::memory_order_relaxed), 0);
    }
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(log.readAll());
    EXPECT_EQ(text.count(QStringLiteral("上一处理器外层消息")), 1);
    // Qt 在处理器重入时直接走 stderr 而不调用已安装的处理器，所以这里没有重复记录。
    EXPECT_FALSE(text.contains(QStringLiteral("上一处理器嵌套消息")));
}

#ifndef QT_DEBUG
// HydrocapLogging 在 QT_DEBUG 构建里把文件门槛设为 Debug；只在 Release 类构建中验证
// Debug 消息被后端级别过滤掉。
TEST(GuiLoggingTest, SkipsFilteredDebugMessagesBeforeLoggingButStillForwardsToPreviousHandler)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const ScopedMessageHandler installed(countingPreviousHandler);
    QString path;
    {
        HydrocapLogging logging(temporary.path());
        path = logging.logPath();
        g_countingPreviousCalls.store(0, std::memory_order_relaxed);
        QMessageLogger("src/gui/editor.cpp", 21, "exportClip", "filtered.debug")
            .debug().noquote() << QStringLiteral("调试过滤探针");
        QMessageLogger("src/gui/editor.cpp", 22, "exportClip", "kept.warning")
            .warning().noquote() << QStringLiteral("警告保留探针");
        // 被级别过滤的 debug 消息不再构造日志文本，但仍必须原样交还给 previous handler。
        EXPECT_EQ(g_countingPreviousCalls.load(std::memory_order_relaxed), 2);
    }
    QFile log(path);
    ASSERT_TRUE(log.open(QIODevice::ReadOnly));
    const QString text = QString::fromUtf8(log.readAll());
    EXPECT_FALSE(text.contains(QStringLiteral("调试过滤探针")));
    EXPECT_FALSE(text.contains(QStringLiteral("filtered.debug")));
    EXPECT_TRUE(text.contains(QStringLiteral("[kept.warning] editor.cpp:22 警告保留探针")));
}
#endif

TEST(GuiLoggingTest, CleanupOnlyRemovesRecognizedGuiLogsIncludingRotatedFiles)
{
    QTemporaryDir temporary;
    ASSERT_TRUE(temporary.isValid());
    const auto unrelated = temporary.filePath(QStringLiteral("hydrocap-manual.log"));
    ASSERT_TRUE(QFile(unrelated).open(QIODevice::WriteOnly));
    const QDateTime base(QDate(2020, 1, 1), QTime(0, 0));
    for (int i = 0; i < 36; ++i) {
        // 构造历史轮转副本，使用远离当前 PID 范围的测试编号。
        const auto path = temporary.filePath(QStringLiteral("hydrocap-20000101-0000%1-99999991.1.log")
                                                  .arg(i, 2, 10, QLatin1Char('0')));
        QFile file(path);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        file.write("old");
        ASSERT_TRUE(file.setFileTime(base.addSecs(i * 60), QFileDevice::FileModificationTime));
    }
    {
        HydrocapLogging logging(temporary.path());
    }
    EXPECT_TRUE(QFile::exists(unrelated));
    const auto rotated = QDir(temporary.path()).entryList({QStringLiteral("hydrocap-*.1.log")}, QDir::Files);
    EXPECT_EQ(rotated.size(), 29);
    // 只有超过保留额度的最旧文件被删除，最新历史日志必须留下。
    EXPECT_FALSE(QFile::exists(temporary.filePath(QStringLiteral("hydrocap-20000101-000000-99999991.1.log"))));
    EXPECT_FALSE(QFile::exists(temporary.filePath(QStringLiteral("hydrocap-20000101-000006-99999991.1.log"))));
    EXPECT_TRUE(QFile::exists(temporary.filePath(QStringLiteral("hydrocap-20000101-000007-99999991.1.log"))));
    EXPECT_TRUE(QFile::exists(temporary.filePath(QStringLiteral("hydrocap-20000101-000035-99999991.1.log"))));
}

} // namespace
} // namespace hydrocap::gui
