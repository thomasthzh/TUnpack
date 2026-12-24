#pragma once
#include "input.hpp"
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

namespace lu {
struct Password {
    std::wstring value;
    uint64_t uses=0, last=0;
    std::wstring directory;
};
struct PasswordImport {size_t added=0,duplicates=0;};
struct PasswordImportFailure {fs::path file;std::wstring message;};
struct PasswordImportBatch {PasswordImport totals;size_t files=0;std::vector<PasswordImportFailure> failures;};
class PasswordBook {
    struct HintFileMeta {
        bool exists=false;
        uint64_t size=0;
        fs::file_time_type writeTime{};
        bool operator==(const HintFileMeta& other) const = default;
    };
    struct DirectoryHintCache {
        std::array<HintFileMeta,5> files{};
        std::vector<std::wstring> hints;
        uint64_t lastUsed=0;
    };
    fs::path file_;
    std::vector<Password> entries_;
    uint64_t version_=0;
    uint64_t persistedVersion_=0;
    mutable std::mutex mutex_;
    mutable std::mutex saveMutex_;
    mutable std::mutex hintCacheMutex_;
    mutable std::unordered_map<std::wstring,DirectoryHintCache> hintCache_;
    mutable uint64_t hintCacheClock_=0;
    mutable std::atomic<uint64_t> rankedCalls_{0};
    mutable std::atomic<uint64_t> hintFileReads_{0};
    mutable std::atomic<uint64_t> hintCacheHits_{0};
    void persistSnapshot(uint64_t targetVersion,const std::string& plaintext);
    std::vector<std::wstring> directoryHints(const fs::path& file) const;
public:
    explicit PasswordBook(fs::path file={});
    size_t count() const;
    PasswordImport add(const std::vector<std::wstring>& values);
    PasswordImport preview(const std::vector<std::wstring>& values) const;
    std::vector<Password> snapshot() const;
    void success(const std::wstring& value,const fs::path& file);
    std::vector<std::wstring> ranked(const fs::path& file,const std::wstring& preferred={}) const;
    PasswordImport importText(const fs::path& file);
    PasswordImportBatch importTexts(const std::vector<fs::path>& files);
    uint64_t rankedCalls() const { return rankedCalls_.load(std::memory_order_relaxed); }
    uint64_t hintFileReads() const { return hintFileReads_.load(std::memory_order_relaxed); }
    uint64_t hintCacheHits() const { return hintCacheHits_.load(std::memory_order_relaxed); }
};
std::vector<std::wstring> splitLines(const std::wstring& text);
}
