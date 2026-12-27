#include "settings.hpp"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cwctype>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace sysdash {
namespace {

constexpr std::size_t kMaximumSettingsBytes = 64 * 1024;

struct JsonValue {
    enum class Type { Null, Boolean, Number, String, Object, Array } type{Type::Null};
    bool boolean{};
    bool integer{};
    std::int64_t number{};
    std::wstring string;
    std::vector<std::pair<std::wstring, JsonValue>> object;
    std::vector<JsonValue> array;
};

bool ValidUtf16(std::wstring_view value) noexcept {
    for (std::size_t index = 0; index < value.size(); ++index) {
        const unsigned ch = static_cast<unsigned>(value[index]);
        if (ch >= 0xDC00 && ch <= 0xDFFF) return false;
        if (ch >= 0xD800 && ch <= 0xDBFF) {
            if (++index >= value.size()) return false;
            const unsigned next = static_cast<unsigned>(value[index]);
            if (next < 0xDC00 || next > 0xDFFF) return false;
        }
    }
    return true;
}

class JsonParser final {
public:
    explicit JsonParser(std::wstring_view input) : input_(input) {}

    bool Parse(JsonValue& value) {
        SkipWhitespace();
        if (!ParseValue(value, 0)) return false;
        SkipWhitespace();
        return position_ == input_.size();
    }

private:
    void SkipWhitespace() noexcept {
        while (position_ < input_.size()) {
            const wchar_t ch = input_[position_];
            if (ch != L' ' && ch != L'\t' && ch != L'\r' && ch != L'\n') break;
            ++position_;
        }
    }

    bool Consume(wchar_t expected) noexcept {
        SkipWhitespace();
        if (position_ >= input_.size() || input_[position_] != expected) return false;
        ++position_;
        return true;
    }

    bool ParseValue(JsonValue& value, unsigned depth) {
        if (depth > 16) return false;
        SkipWhitespace();
        if (position_ >= input_.size()) return false;
        const wchar_t ch = input_[position_];
        if (ch == L'{') return ParseObject(value, depth + 1);
        if (ch == L'[') return ParseArray(value, depth + 1);
        if (ch == L'"') {
            value.type = JsonValue::Type::String;
            return ParseString(value.string);
        }
        if (ch == L't' && ConsumeLiteral(L"true")) {
            value.type = JsonValue::Type::Boolean;
            value.boolean = true;
            return true;
        }
        if (ch == L'f' && ConsumeLiteral(L"false")) {
            value.type = JsonValue::Type::Boolean;
            value.boolean = false;
            return true;
        }
        if (ch == L'n' && ConsumeLiteral(L"null")) {
            value.type = JsonValue::Type::Null;
            return true;
        }
        return ParseNumber(value);
    }

    bool ConsumeLiteral(std::wstring_view literal) noexcept {
        if (input_.substr(position_, literal.size()) != literal) return false;
        position_ += literal.size();
        return true;
    }

    bool ParseString(std::wstring& output) {
        if (!Consume(L'"')) return false;
        output.clear();
        while (position_ < input_.size()) {
            wchar_t ch = input_[position_++];
            if (ch == L'"') return ValidUtf16(output);
            if (ch < 0x20) return false;
            if (ch != L'\\') {
                output.push_back(ch);
                continue;
            }
            if (position_ >= input_.size()) return false;
            ch = input_[position_++];
            switch (ch) {
            case L'"': output.push_back(L'"'); break;
            case L'\\': output.push_back(L'\\'); break;
            case L'/': output.push_back(L'/'); break;
            case L'b': output.push_back(L'\b'); break;
            case L'f': output.push_back(L'\f'); break;
            case L'n': output.push_back(L'\n'); break;
            case L'r': output.push_back(L'\r'); break;
            case L't': output.push_back(L'\t'); break;
            case L'u': {
                if (input_.size() - position_ < 4) return false;
                unsigned codepoint = 0;
                for (int index = 0; index < 4; ++index) {
                    const wchar_t digit = input_[position_++];
                    codepoint <<= 4;
                    if (digit >= L'0' && digit <= L'9') codepoint += static_cast<unsigned>(digit - L'0');
                    else if (digit >= L'a' && digit <= L'f') codepoint += static_cast<unsigned>(digit - L'a' + 10);
                    else if (digit >= L'A' && digit <= L'F') codepoint += static_cast<unsigned>(digit - L'A' + 10);
                    else return false;
                }
                output.push_back(static_cast<wchar_t>(codepoint));
                break;
            }
            default: return false;
            }
        }
        return false;
    }

    bool ParseNumber(JsonValue& value) {
        SkipWhitespace();
        const std::size_t start = position_;
        if (position_ < input_.size() && input_[position_] == L'-') ++position_;
        if (position_ >= input_.size() || input_[position_] < L'0' || input_[position_] > L'9') return false;
        if (input_[position_] == L'0') {
            ++position_;
            if (position_ < input_.size() && input_[position_] >= L'0' && input_[position_] <= L'9') return false;
        } else {
            while (position_ < input_.size() && input_[position_] >= L'0' && input_[position_] <= L'9') ++position_;
        }
        bool integral = true;
        if (position_ < input_.size() && input_[position_] == L'.') {
            integral = false;
            ++position_;
            const std::size_t fractionStart = position_;
            while (position_ < input_.size() && input_[position_] >= L'0' && input_[position_] <= L'9') ++position_;
            if (fractionStart == position_) return false;
        }
        if (position_ < input_.size() && (input_[position_] == L'e' || input_[position_] == L'E')) {
            integral = false;
            ++position_;
            if (position_ < input_.size() && (input_[position_] == L'-' || input_[position_] == L'+')) ++position_;
            const std::size_t exponentStart = position_;
            while (position_ < input_.size() && input_[position_] >= L'0' && input_[position_] <= L'9') ++position_;
            if (exponentStart == position_) return false;
        }
        value.type = JsonValue::Type::Number;
        value.integer = false;
        // Fractional or oversized numbers remain valid in unknown fields. Known settings
        // require exact in-range integers and are checked separately.
        if (!integral) return true;
        std::size_t digitPosition = start;
        const bool negative = input_[digitPosition] == L'-';
        if (negative) ++digitPosition;
        const std::uint64_t limit = negative
            ? static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1
            : static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)());
        std::uint64_t magnitude = 0;
        for (; digitPosition < position_; ++digitPosition) {
            const auto digit = static_cast<std::uint64_t>(input_[digitPosition] - L'0');
            if (magnitude > (limit - digit) / 10) return true;
            magnitude = magnitude * 10 + digit;
        }
        const std::int64_t parsed = negative
            ? (magnitude == limit ? (std::numeric_limits<std::int64_t>::min)() : -static_cast<std::int64_t>(magnitude))
            : static_cast<std::int64_t>(magnitude);
        value.integer = true;
        value.number = parsed;
        return true;
    }

    bool ParseObject(JsonValue& value, unsigned depth) {
        if (!Consume(L'{')) return false;
        value.type = JsonValue::Type::Object;
        value.object.clear();
        SkipWhitespace();
        if (Consume(L'}')) return true;
        for (;;) {
            std::wstring name;
            if (!ParseString(name) || !Consume(L':')) return false;
            JsonValue member;
            if (!ParseValue(member, depth)) return false;
            for (const auto& existing : value.object) {
                if (existing.first == name) return false;
            }
            value.object.emplace_back(std::move(name), std::move(member));
            if (value.object.size() > 128) return false;
            SkipWhitespace();
            if (Consume(L'}')) return true;
            if (!Consume(L',')) return false;
        }
    }

    bool ParseArray(JsonValue& value, unsigned depth) {
        if (!Consume(L'[')) return false;
        value.type = JsonValue::Type::Array;
        value.array.clear();
        SkipWhitespace();
        if (Consume(L']')) return true;
        for (;;) {
            JsonValue element;
            if (!ParseValue(element, depth)) return false;
            value.array.push_back(std::move(element));
            if (value.array.size() > 128) return false;
            SkipWhitespace();
            if (Consume(L']')) return true;
            if (!Consume(L',')) return false;
        }
    }

    std::wstring_view input_;
    std::size_t position_{};
};

const JsonValue* FindMember(const JsonValue& object, std::wstring_view name) noexcept {
    if (object.type != JsonValue::Type::Object) return nullptr;
    const JsonValue* found = nullptr;
    for (const auto& item : object.object) {
        if (item.first == name) {
            if (found) return nullptr; // Duplicate known keys are ambiguous and therefore invalid.
            found = &item.second;
        }
    }
    return found;
}

bool GetInteger(const JsonValue& object, std::wstring_view key, int& destination) noexcept {
    const JsonValue* value = FindMember(object, key);
    if (!value) return true;
    if (value->type != JsonValue::Type::Number || !value->integer || value->number < std::numeric_limits<int>::min() || value->number > std::numeric_limits<int>::max()) return false;
    destination = static_cast<int>(value->number);
    return true;
}

bool GetBoolean(const JsonValue& object, std::wstring_view key, bool& destination) noexcept {
    const JsonValue* value = FindMember(object, key);
    if (!value) return true;
    if (value->type != JsonValue::Type::Boolean) return false;
    destination = value->boolean;
    return true;
}

bool GetEnum(const JsonValue& object, std::wstring_view key, int maximum, int& destination) noexcept {
    const JsonValue* value = FindMember(object, key);
    if (!value) return true;
    if (value->type != JsonValue::Type::Number || !value->integer || value->number < 0 || value->number > maximum) return false;
    destination = static_cast<int>(value->number);
    return true;
}

bool GetString(const JsonValue& object, std::wstring_view key, std::wstring& destination) {
    const JsonValue* value = FindMember(object, key);
    if (!value) return true;
    if (value->type != JsonValue::Type::String || value->string.size() > 512) return false;
    destination = value->string;
    return true;
}

void Normalize(Settings& settings) noexcept {
    if (static_cast<unsigned>(settings.colorTheme) > 2) settings.colorTheme = ColorTheme::Daylight;
    if (static_cast<unsigned>(settings.chartStyle) > 3) settings.chartStyle = ChartStyle::Bars;
    else if (settings.chartStyle == ChartStyle::LegacyLine) settings.chartStyle = ChartStyle::Wave;
    if (static_cast<unsigned>(settings.anchor) > 9) settings.anchor = Anchor::BottomRight;
    settings.widthDip = (std::clamp(settings.widthDip, 340, 560) / 20) * 20;
    settings.heightDip = (std::clamp(settings.heightDip, 240, 420) / 20) * 20;
    settings.offsetXDip = std::clamp(settings.offsetXDip, -32768, 32768);
    settings.offsetYDip = std::clamp(settings.offsetYDip, -32768, 32768);
    if (settings.monitorDevice.size() > 512) settings.monitorDevice.resize(512);
}

bool GetPaths(std::wstring& directory, std::wstring& file) {
    std::array<wchar_t, MAX_PATH> localAppData{};
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_CREATE, nullptr, SHGFP_TYPE_CURRENT, localAppData.data()))) return false;
    directory.assign(localAppData.data());
    directory += L"\\SysDashWidget";
    file = directory + L"\\settings.json";
    return true;
}

bool EnsureDirectory(const std::wstring& path) noexcept {
    if (CreateDirectoryW(path.c_str(), nullptr)) return true;
    if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool ReadFile(const std::wstring& path, std::wstring& text, bool& exists) {
    exists = false;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return true;
        return false;
    }
    exists = true;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || static_cast<unsigned long long>(size.QuadPart) > kMaximumSettingsBytes) {
        CloseHandle(file);
        return false;
    }
    const DWORD bytes = static_cast<DWORD>(size.QuadPart);
    std::vector<char> contents(bytes);
    DWORD read = 0;
    const bool readOk = bytes == 0 || (::ReadFile(file, contents.data(), bytes, &read, nullptr) && read == bytes);
    CloseHandle(file);
    if (!readOk) return false;
    if (contents.size() >= 3 && static_cast<unsigned char>(contents[0]) == 0xEF && static_cast<unsigned char>(contents[1]) == 0xBB && static_cast<unsigned char>(contents[2]) == 0xBF) contents.erase(contents.begin(), contents.begin() + 3);
    if (contents.empty()) return false;
    const int required = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, contents.data(), static_cast<int>(contents.size()), nullptr, 0);
    if (required <= 0) return false;
    text.resize(static_cast<std::size_t>(required));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, contents.data(), static_cast<int>(contents.size()), text.data(), required) == required;
}

void BackupCorrupt(const std::wstring& path) noexcept {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t suffix[48]{};
    swprintf_s(suffix, L".corrupt-%04u%02u%02u-%02u%02u%02u-%03u", now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    std::wstring backup = path + suffix;
    MoveFileExW(path.c_str(), backup.c_str(), MOVEFILE_WRITE_THROUGH);
}

bool ParseSettings(std::wstring_view text, Settings& settings) {
    JsonValue root;
    JsonParser parser(text);
    if (!parser.Parse(root) || root.type != JsonValue::Type::Object) return false;
    int chart = static_cast<int>(settings.chartStyle);
    int theme = static_cast<int>(settings.colorTheme);
    int anchor = static_cast<int>(settings.anchor);
    if (!GetEnum(root, L"chartStyle", 3, chart) ||
        !GetEnum(root, L"colorTheme", 2, theme) ||
        !GetEnum(root, L"anchor", 9, anchor) ||
        !GetInteger(root, L"widthDip", settings.widthDip) ||
        !GetInteger(root, L"heightDip", settings.heightDip) ||
        !GetInteger(root, L"offsetXDip", settings.offsetXDip) ||
        !GetInteger(root, L"offsetYDip", settings.offsetYDip) ||
        !GetBoolean(root, L"desktopPinned", settings.desktopPinned) ||
        !GetBoolean(root, L"clickThrough", settings.clickThrough) ||
        !GetString(root, L"monitorDevice", settings.monitorDevice)) return false;
    settings.chartStyle = static_cast<ChartStyle>(chart);
    settings.colorTheme = static_cast<ColorTheme>(theme);
    settings.anchor = static_cast<Anchor>(anchor);
    Normalize(settings);
    return true;
}

void AppendEscapedJson(std::wstring_view value, std::wstring& output) {
    static constexpr wchar_t digits[] = L"0123456789abcdef";
    output.push_back(L'"');
    for (const wchar_t ch : value) {
        switch (ch) {
        case L'"': output += L"\\\""; break;
        case L'\\': output += L"\\\\"; break;
        case L'\b': output += L"\\b"; break;
        case L'\f': output += L"\\f"; break;
        case L'\n': output += L"\\n"; break;
        case L'\r': output += L"\\r"; break;
        case L'\t': output += L"\\t"; break;
        default:
            if (ch < 0x20) {
                output += L"\\u00";
                output.push_back(digits[(static_cast<unsigned>(ch) >> 4) & 0xF]);
                output.push_back(digits[static_cast<unsigned>(ch) & 0xF]);
            } else {
                output.push_back(ch);
            }
        }
    }
    output.push_back(L'"');
}

bool WriteUtf8Atomically(const std::wstring& path, const std::wstring& text) {
    const int byteCount = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (byteCount <= 0) return false;
    std::vector<char> bytes(static_cast<std::size_t>(byteCount));
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), bytes.data(), byteCount, nullptr, nullptr) != byteCount) return false;

    wchar_t temporaryName[MAX_PATH]{};
    const DWORD pathLength = GetTempFileNameW(path.substr(0, path.find_last_of(L'\\')).c_str(), L"sdw", 0, temporaryName);
    if (pathLength == 0) return false;
    HANDLE temporary = CreateFileW(temporaryName, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (temporary == INVALID_HANDLE_VALUE) {
        DeleteFileW(temporaryName);
        return false;
    }
    std::size_t offset = 0;
    bool ok = true;
    while (offset < bytes.size()) {
        const DWORD remaining = static_cast<DWORD>(std::min<std::size_t>(bytes.size() - offset, std::numeric_limits<DWORD>::max()));
        DWORD written = 0;
        if (!WriteFile(temporary, bytes.data() + offset, remaining, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok) ok = FlushFileBuffers(temporary) != FALSE;
    CloseHandle(temporary);
    if (!ok || !MoveFileExW(temporaryName, path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporaryName);
        return false;
    }
    return true;
}

} // namespace

Settings SettingsStore::Load() {
    Settings settings;
    std::wstring directory;
    std::wstring path;
    if (!GetPaths(directory, path)) return settings;
    if (!EnsureDirectory(directory)) return settings;

    std::wstring text;
    bool exists = false;
    if (!ReadFile(path, text, exists)) {
        if (exists) BackupCorrupt(path);
        return settings;
    }
    if (!exists) return settings;

    Settings loaded = settings;
    if (!ParseSettings(text, loaded)) {
        BackupCorrupt(path);
        return settings;
    }
    return loaded;
}

bool SettingsStore::Save(const Settings& input) noexcept {
    try {
        Settings settings = input;
        Normalize(settings);
        std::wstring directory;
        std::wstring path;
        if (!GetPaths(directory, path) || !EnsureDirectory(directory)) return false;

        std::wstring json = L"{\n  \"version\": 1,\n";
        json += L"  \"chartStyle\": " + std::to_wstring(static_cast<int>(settings.chartStyle)) + L",\n";
        json += L"  \"colorTheme\": " + std::to_wstring(static_cast<int>(settings.colorTheme)) + L",\n";
        json += L"  \"anchor\": " + std::to_wstring(static_cast<int>(settings.anchor)) + L",\n";
        json += L"  \"widthDip\": " + std::to_wstring(settings.widthDip) + L",\n";
        json += L"  \"heightDip\": " + std::to_wstring(settings.heightDip) + L",\n";
        json += L"  \"offsetXDip\": " + std::to_wstring(settings.offsetXDip) + L",\n";
        json += L"  \"offsetYDip\": " + std::to_wstring(settings.offsetYDip) + L",\n";
        json += L"  \"desktopPinned\": " + std::wstring(settings.desktopPinned ? L"true" : L"false") + L",\n";
        json += L"  \"clickThrough\": " + std::wstring(settings.clickThrough ? L"true" : L"false") + L",\n";
        json += L"  \"monitorDevice\": ";
        AppendEscapedJson(settings.monitorDevice, json);
        json += L"\n}\n";
        return WriteUtf8Atomically(path, json);
    } catch (...) {
        return false;
    }
}

bool SettingsStore::VerifyLegacySettingsCompatibility() noexcept {
    try {
        Settings settings{};
        constexpr std::wstring_view legacy =
            L"{\"background\":2,\"tileStyle\":2,\"chartStyle\":1,\"colorTheme\":2}";
        return ParseSettings(legacy, settings) &&
            settings.chartStyle == ChartStyle::Wave &&
            settings.colorTheme == ColorTheme::System;
    } catch (...) {
        return false;
    }
}

} // namespace sysdash
