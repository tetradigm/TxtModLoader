#pragma once

#include "common.h"

namespace tml::fsutil {

// Case-insensitively replaces {mod_dir}, {dll_dir}, and {exe_dir} (no trailing slash).
// Does not strip quotes; callers parsing INI/widget syntax should call Unquote() first.
std::string ExpandPathMacros(const std::string& raw);

// Expands macros, converts '/' to '\', resolves relative paths against the DLL directory,
// and normalizes with GetFullPathNameW. Returns empty string on empty/invalid input.
std::wstring ResolveModPath(const std::string& rawPath);

// Returns true iff rawPath resolves to an existing non-directory file on disk.
bool FileExists(const std::string& rawPath);

// Lists direct child files in rawDir matching comma/semicolon-separated extensions
// (case-insensitive; accepts ".mp3,.ogg,.wav,.flac" or "mp3,ogg,wav,flac"; empty/"*"/".*" matches all).
// Returns bare filenames sorted case-insensitively (case-sensitive tie-breaker).
std::vector<std::string> ListMatchingFiles(const std::string& rawDir, const std::string& extCsv);

size_t CountMatchingFiles(const std::string& rawDir, const std::string& extCsv);

// Returns the 0-based bare filename at index in ListMatchingFiles(), or "" if out of bounds.
std::string GetMatchingFileAt(const std::string& rawDir, const std::string& extCsv, int64_t index);

} // namespace tml::fsutil
