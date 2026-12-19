/**
 * @file main.cpp
 * @brief 测试用的"文件占用器"：占住一个文件，直到父进程放手。
 *
 * 为什么需要它：`--recover` 的"收尾成功但源删不掉"这条降级路径，必须在**另一个进程**
 * 里真的占住文件才能触发。在测试进程里自己 `CreateFile` 占住不够贴近现实，而且
 * `FILE_ATTRIBUTE_READONLY` 挡不住 MSVC 的 `std::filesystem::remove`（它会清掉只读属性
 * 再删），所以那种写法测不到任何东西。
 *
 * 占用方式：`CreateFile` 只要 `GENERIC_READ`，共享读写但**不共享 delete**。Windows 的
 * 删除与改名共用同一个 `FILE_SHARE_DELETE` 检查，所以两者都会被拒（实测均为
 * `ERROR_SHARING_VIOLATION`，winerror 32）。这正是"最坏情况"：成品已经写好，源却动不了。
 *
 * 生命周期由父进程的 stdin 控制：启动后往 stdout 打一行 `locked`，之后阻塞在 stdin 上；
 * 父进程关掉写端（或写一行 `quit`）即视为放开，工具立刻关闭句柄并退出。这样测试可以
 * 在"占用中"做事，做完一关管道占用就消失，不靠 sleep 也不靠超时。
 *
 * 用法：
 *   hydrocap_file_lock <文件>
 *
 * 退出码：0 正常放开；2 参数或打开失败。
 */

#include <windows.h>

#include <cstdio>
#include <string>

namespace {

/**
 * @brief 把宽字符串转成 UTF-8，只用于打印错误。
 * @param[in] text 宽字符串。
 * @return UTF-8 文本。
 */
std::string toUtf8(const std::wstring& text)
{
    if (text.empty()) {
        return {};
    }
    const int size = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                          nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string out(static_cast<std::size_t>(size), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                          nullptr, nullptr);
    return out;
}

/**
 * @brief 等在 stdin 上直到父进程放手。
 * @return true 表示正常放开。
 * @note 管道写端被关闭时 ReadFile 返回 FALSE，错误是 ERROR_BROKEN_PIPE —— 这是正常路径。
 */
bool waitForRelease()
{
    const HANDLE input = ::GetStdHandle(STD_INPUT_HANDLE);
    if (input == nullptr || input == INVALID_HANDLE_VALUE) {
        return false;
    }
    char buffer[64];
    for (;;) {
        DWORD received = 0;
        if (!::ReadFile(input, buffer, sizeof(buffer), &received, nullptr) || received == 0) {
            return true; // 写端关了，等同于"放开"。
        }
        if (std::string(buffer, received).find("quit") != std::string::npos) {
            return true;
        }
    }
}

} // namespace

int wmain(int argc, wchar_t** argv)
{
    ::SetConsoleOutputCP(CP_UTF8);

    if (argc != 2) {
        std::fprintf(stderr, "usage: hydrocap_file_lock <file>\n");
        return 2;
    }

    const std::wstring file = argv[1];
    const HANDLE opened =
        ::CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (opened == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "cannot open %s: GetLastError=%lu\n", toUtf8(file).c_str(),
                     static_cast<unsigned long>(::GetLastError()));
        return 2;
    }

    // 这一行是握手：父进程读到它才知道"已经占住了"，否则可能抢在占用生效之前去删。
    std::printf("locked\n");
    std::fflush(stdout);

    (void)waitForRelease();
    ::CloseHandle(opened);

    std::printf("released\n");
    std::fflush(stdout);
    return 0;
}
