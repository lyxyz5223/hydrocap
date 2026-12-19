#include "ipc/hydrocaplijson.h"

#include <cstdio>
#include <cstddef>
#include <limits>

namespace hydrocap::ipc {
namespace {

/**
 * @brief 是不是 JSON 允许的空白。
 * @param[in] ch 字符。
 * @return true 表示空格、制表、换行之一。
 */
bool isJsonSpace(char ch) noexcept
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

/**
 * @brief 把一个字节按 \u00XX 形式追加。
 * @param[in,out] out  目标文本。
 * @param[in]     byte 待转义字节。
 */
void appendUnicodeEscape(std::string& out, unsigned char byte)
{
    char buffer[7]{};
    std::snprintf(buffer, sizeof(buffer), "\\u%04X", static_cast<unsigned>(byte));
    out.append(buffer);
}

/**
 * @brief 把 4 位十六进制转成码点。
 * @param[in] text 4 个字符。
 * @param[out] point 码点。
 * @return true 表示 4 个字符都是十六进制数字。
 */
bool parseHex4(std::string_view text, unsigned& point)
{
    if (text.size() != 4) {
        return false;
    }
    unsigned value = 0;
    for (const char character : text) {
        value <<= 4U;
        if (character >= '0' && character <= '9') {
            value |= static_cast<unsigned>(character - '0');
        } else if (character >= 'a' && character <= 'f') {
            value |= static_cast<unsigned>(character - 'a' + 10);
        } else if (character >= 'A' && character <= 'F') {
            value |= static_cast<unsigned>(character - 'A' + 10);
        } else {
            return false;
        }
    }
    point = value;
    return true;
}

/**
 * @brief 把码点按 UTF-8 追加。
 * @param[in,out] out   目标文本。
 * @param[in]     point 码点。
 */
void appendUtf8(std::string& out, unsigned point)
{
    if (point <= 0x7FU) {
        out.push_back(static_cast<char>(point));
    } else if (point <= 0x7FFU) {
        out.push_back(static_cast<char>(0xC0U | (point >> 6U)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else if (point <= 0xFFFFU) {
        out.push_back(static_cast<char>(0xE0U | (point >> 12U)));
        out.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    } else {
        // 代理对合成后落在基本平面之外，UTF-8 要四个字节。
        out.push_back(static_cast<char>(0xF0U | (point >> 18U)));
        out.push_back(static_cast<char>(0x80U | ((point >> 12U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | ((point >> 6U) & 0x3FU)));
        out.push_back(static_cast<char>(0x80U | (point & 0x3FU)));
    }
}

/**
 * @brief 从 `"` 之后开始解一个字符串。
 * @param[in]  text  完整文本。
 * @param[in]  start 开引号之后的位置。
 * @param[out] value 解出的值。
 * @param[out] end   闭引号之后的位置。
 * @return true 表示字符串合法且已闭合。
 */
bool decodeString(std::string_view text, std::size_t start, std::string& value, std::size_t& end)
{
    value.clear();
    std::size_t index = start;
    while (index < text.size()) {
        const char character = text[index];
        if (character == '"') {
            end = index + 1;
            return true;
        }
        if (character != '\\') {
            value.push_back(character);
            ++index;
            continue;
        }
        if (index + 1 >= text.size()) {
            return false;
        }
        const char escaped = text[index + 1];
        switch (escaped) {
        case '"': value.push_back('"'); break;
        case '\\': value.push_back('\\'); break;
        case '/': value.push_back('/'); break;
        case 'b': value.push_back('\b'); break;
        case 'f': value.push_back('\f'); break;
        case 'n': value.push_back('\n'); break;
        case 'r': value.push_back('\r'); break;
        case 't': value.push_back('\t'); break;
        case 'u': {
            unsigned point = 0;
            if (index + 6 > text.size() || !parseHex4(text.substr(index + 2, 4), point)) {
                return false;
            }
            index += 6;
            // UTF-16 代理对：高位代理必须紧跟一个低位代理，合成一个码点再编码。
            // 孤立的高位或低位代理都是非法序列，按损坏处理，不猜。
            if (point >= 0xD800U && point <= 0xDBFFU) {
                unsigned low = 0;
                if (index + 6 > text.size() || text[index] != '\\' || text[index + 1] != 'u'
                    || !parseHex4(text.substr(index + 2, 4), low)
                    || low < 0xDC00U || low > 0xDFFFU) {
                    return false;
                }
                index += 6;
                point = 0x10000U + ((point - 0xD800U) << 10U) + (low - 0xDC00U);
            } else if (point >= 0xDC00U && point <= 0xDFFFU) {
                return false;
            }
            appendUtf8(value, point);
            continue;
        }
        default:
            return false; // 未知转义：按损坏处理，不猜
        }
        index += 2;
    }
    return false; // 没闭合
}

/**
 * @brief 找到某个 key 之后的值起点。
 * @param[in]  document 文本。
 * @param[in]  key      键名。
 * @param[out] start    值的第一个字符下标。
 * @return true 表示找到了 `"key"` 且其后有冒号。
 */
bool findValueStart(std::string_view document, std::string_view key, std::size_t& start)
{
    // 只认最外层对象的键。以前直接 document.find("\"cmd\""), `{"extra":{"cmd":"stop"},
    // "cmd":"status"}` 会取到嵌套对象里的那个 stop——合法 JSON，但读错了层级。
    //
    // 判定方式：按大括号/方括号深度扫描，字符串字面量整段跳过（里面的 `"cmd"` 是
    // 内容不是键），只在深度 1 处把「后面紧跟冒号」的字符串当成键。
    std::size_t index = 0;
    int depth = 0;
    while (index < document.size()) {
        const char ch = document[index];
        if (ch == '"') {
            std::size_t end = index + 1;
            while (end < document.size() && document[end] != '"') {
                if (document[end] == '\\') {
                    ++end; // 跳过 `\"` 里的被转义字符，否则会把字符串提前截断
                }
                ++end;
            }
            if (end >= document.size()) {
                return false; // 字符串没有闭合，整份文档就是坏的
            }
            if (depth == 1 && end - index - 1 == key.size()
                && document.compare(index + 1, key.size(), key) == 0) {
                std::size_t position = end + 1;
                while (position < document.size() && isJsonSpace(document[position])) {
                    ++position;
                }
                if (position < document.size() && document[position] == ':') {
                    ++position;
                    while (position < document.size() && isJsonSpace(document[position])) {
                        ++position;
                    }
                    start = position;
                    return true;
                }
            }
            index = end + 1;
            continue;
        }
        if (ch == '{' || ch == '[') {
            ++depth;
        } else if (ch == '}' || ch == ']') {
            --depth;
        }
        ++index;
    }
    return false;
}

} // namespace

std::string jsonQuote(std::string_view text)
{
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        switch (character) {
        case '"': out.append("\\\""); break;
        case '\\': out.append("\\\\"); break;
        case '\b': out.append("\\b"); break;
        case '\f': out.append("\\f"); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
            if (byte < 0x20U) {
                appendUnicodeEscape(out, byte);
            } else {
                out.push_back(character);
            }
            break;
        }
    }
    out.push_back('"');
    return out;
}

bool jsonFindString(std::string_view document, std::string_view key, std::string& value)
{
    std::size_t start = 0;
    if (!findValueStart(document, key, start)) {
        return false;
    }
    if (start >= document.size() || document[start] != '"') {
        return false;
    }
    std::size_t end = 0;
    return decodeString(document, start + 1, value, end);
}

bool jsonFindInteger(std::string_view document, std::string_view key, std::int64_t& value)
{
    std::size_t start = 0;
    if (!findValueStart(document, key, start)) {
        return false;
    }
    bool negative = false;
    if (start < document.size() && document[start] == '-') {
        negative = true;
        ++start;
    }
    if (start >= document.size() || document[start] < '0' || document[start] > '9') {
        return false;
    }
    // 按负方向累加：int64 的负半轴比正半轴多一个值，只有这样 -9223372036854775808
    // 才能表示出来（先按正的累加再取负，那个值根本存不下）。
    std::int64_t parsed = 0;
    while (start < document.size() && document[start] >= '0' && document[start] <= '9') {
        const std::int64_t digit = document[start] - '0';
        // 溢出必须在乘之前判：写坏（或被手工改坏）的 session.json 里塞一串长数字，
        // 无检查的累加是未定义行为，绕过 pid 上限校验之后可能变成一个合法 pid。
        if (parsed < (std::numeric_limits<std::int64_t>::min() + digit) / 10) {
            return false;
        }
        parsed = parsed * 10 - digit;
        ++start;
    }
    if (!negative && parsed < -std::numeric_limits<std::int64_t>::max()) {
        return false; // 只可能是 9223372036854775808：正号下超出 int64 上界
    }
    value = negative ? parsed : -parsed;
    return true;
}

bool jsonFindBool(std::string_view document, std::string_view key, bool& value)
{
    std::size_t start = 0;
    if (!findValueStart(document, key, start)) {
        return false;
    }
    if (document.compare(start, 4, "true") == 0) {
        value = true;
        return true;
    }
    if (document.compare(start, 5, "false") == 0) {
        value = false;
        return true;
    }
    return false;
}

} // namespace hydrocap::ipc
