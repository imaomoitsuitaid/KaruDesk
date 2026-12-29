#pragma once
#include "common.h"
// Self-update from this project's GitHub releases. A file is used only if it matches the SHA-256 GitHub lists for it
// and carries the version it claims; versions never go backwards.
struct Release { std::string version, sha256; };
bool parseRelease(const std::string& json, Release& r);
bool newer(const std::string& a, const std::string& than);
bool latestRelease(Release& r);
bool downloadRelease(const Release& r, const std::wstring& to);
std::string fileVersion(const std::wstring& exe);
bool swapIn(const std::wstring& ready, const std::wstring& target);     // renames only; both on the same disk
bool swapExe(const std::wstring& target, const std::wstring& fresh);     // target may be running; the old one stays as target.old
