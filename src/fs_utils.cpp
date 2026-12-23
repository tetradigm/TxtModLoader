#include "fs_utils.h"
#include "logger.h"

#include <cwctype>

namespace tml::fsutil {

namespace {

std::string StripTrailingSlash(std::string s) {
    while (!s.empty() && (s.back() == '\\' || s.back() == '/')) {
        s.pop_back();
    }
    return s;
}

void ReplaceAllCaseInsensitive(std::string& s, const std::string& from, const std::string& to) {
    if (from.empty()) return;
    std::string lowS = ToLowerAscii(s);
    std::string lowF = ToLowerAscii(from);
    size_t pos = 0;
    while ((pos = lowS.find(lowF, pos)) != std::string::npos) {
        s.replace(pos, from.size(), to);
        lowS.replace(pos, lowF.size(), to);
        pos += to.size();
    }
}

bool ParseExtFilter(const std::string& extCsv, std::vector<std::string>& outExts) {
    outExts.clear();
    bool matchAll = false;
    size_t start = 0;
    while (start <= extCsv.size()) {
        size_t sep = extCsv.find_first_of(",;", start);
        std::string tok = (sep == std::string::npos)
            ? extCsv.substr(start)
            : extCsv.substr(start, sep - start);
        tok = ToLowerAscii(Trim(tok));
        if (!tok.empty()) {
            if (tok == "*" || tok == ".*") {
                matchAll = true;
                break;
            }
            if (tok.front() != '.') {
                tok.insert(tok.begin(), '.');
            }
            outExts.push_back(std::move(tok));
        }
        if (sep == std::string::npos) break;
        start = sep + 1;
    }
    if (outExts.empty()) {
        matchAll = true;
    }
    return matchAll;
}

bool FileMatchesExts(const std::string& fileName, bool matchAll, const std::vector<std::string>& exts) {
    if (matchAll) return true;
    size_t dot = fileName.find_last_of('.');
    if (dot == std::string::npos) return false;
    std::string ext = ToLowerAscii(fileName.substr(dot));
    for (const auto& allowed : exts) {
        if (ext == allowed) return true;
    }
    return false;
}

} // namespace

std::string ExpandPathMacros(const std::string& raw) {
    std::string s = raw;
    std::string dllDir = StripTrailingSlash(WideToUtf8(logger::GetDllDir()));
    std::string exeDir = StripTrailingSlash(WideToUtf8(logger::GetExeDir()));
    ReplaceAllCaseInsensitive(s, "{mod_dir}", dllDir);
    ReplaceAllCaseInsensitive(s, "{dll_dir}", dllDir);
    ReplaceAllCaseInsensitive(s, "{exe_dir}", exeDir);
    return s;
}

std::wstring ResolveModPath(const std::string& rawPath) {
    if (rawPath.empty() || rawPath.find('\0') != std::string::npos) {
        return L"";
    }

    std::string expanded = ExpandPathMacros(rawPath);
    if (expanded.empty() || expanded.find('\0') != std::string::npos) {
        return L"";
    }

    for (char& ch : expanded) {
        if (ch == '/') ch = '\\';
    }

    std::wstring w = Utf8ToWide(expanded);
    if (w.empty() || w.find(L'\0') != std::string::npos) {
        return L"";
    }

    bool isAbs = (w.size() >= 2 && std::iswalpha(static_cast<wint_t>(w[0])) && w[1] == L':') ||
                 (w.rfind(L"\\\\", 0) == 0);
    if (!isAbs) {
        std::wstring base = logger::GetDllDir();
        if (!base.empty() && base.back() != L'\\' && base.back() != L'/') {
            base.push_back(L'\\');
        }
        w = base + w;
    }

    LastErrorGuard guard;
    DWORD needed = GetFullPathNameW(w.c_str(), 0, nullptr, nullptr);
    if (needed == 0) {
        return L"";
    }
    std::wstring normalized(needed, L'\0');
    DWORD written = GetFullPathNameW(w.c_str(), needed, &normalized[0], nullptr);
    if (written == 0) {
        return L"";
    }
    if (written >= needed) {
        normalized.resize(written + 1);
        written = GetFullPathNameW(w.c_str(), written + 1, &normalized[0], nullptr);
        if (written == 0 || written >= normalized.size()) {
            return L"";
        }
    }
    normalized.resize(written);
    return normalized;
}

bool FileExists(const std::string& rawPath) {
    LastErrorGuard guard;
    std::wstring wpath = ResolveModPath(rawPath);
    if (wpath.empty()) return false;
    DWORD attr = GetFileAttributesW(wpath.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::vector<std::string> ListMatchingFiles(const std::string& rawDir, const std::string& extCsv) {
    LastErrorGuard guard;
    std::vector<std::string> out;
    std::wstring dirPath = ResolveModPath(rawDir);
    if (dirPath.empty()) return out;

    DWORD attr = GetFileAttributesW(dirPath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        return out;
    }

    std::vector<std::string> exts;
    bool matchAll = ParseExtFilter(extCsv, exts);

    std::wstring pattern = dirPath;
    if (pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern.push_back(L'\\');
    }
    pattern.push_back(L'*');

    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return out;
    }

    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::string name = WideToUtf8(fd.cFileName);
        if (name.empty()) continue;
        if (FileMatchesExts(name, matchAll, exts)) {
            out.push_back(std::move(name));
        }
    } while (FindNextFileW(hFind, &fd) != FALSE);

    FindClose(hFind);

    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        std::string la = ToLowerAscii(a);
        std::string lb = ToLowerAscii(b);
        if (la != lb) return la < lb;
        return a < b;
    });

    return out;
}

size_t CountMatchingFiles(const std::string& rawDir, const std::string& extCsv) {
    return ListMatchingFiles(rawDir, extCsv).size();
}

std::string GetMatchingFileAt(const std::string& rawDir, const std::string& extCsv, int64_t index) {
    if (index < 0) return "";
    std::vector<std::string> files = ListMatchingFiles(rawDir, extCsv);
    size_t idx = static_cast<size_t>(index);
    if (idx >= files.size()) return "";
    return files[idx];
}

} // namespace tml::fsutil
