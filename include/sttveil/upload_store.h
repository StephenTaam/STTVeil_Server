#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace sttveil {

struct UploadInitResult {
    bool ok = false;
    std::string uploadId;
    std::string error;
};

struct UploadChunkResult {
    bool ok = false;
    bool duplicate = false;
    std::size_t receivedChunks = 0;
    std::string error;
};

struct UploadCompleteResult {
    bool ok = false;
    std::string fileUrl;
    std::string error;
};

struct StoredFileInfo {
    std::string fileUrl;
    std::size_t bytes = 0;
    std::int64_t createdAtMs = 0;
};

class ChunkUploadStore {
public:
    ChunkUploadStore(std::filesystem::path resourceRoot,
                     std::size_t maxUploadBytes,
                     std::size_t maxChunkBytes = 2U * 1024U * 1024U,
                     std::size_t maxActiveUploadsPerOwner = 8,
                     std::size_t maxStoredBytesPerOwner = 512ULL * 1024ULL * 1024ULL,
                     std::size_t maxStoredFilesPerOwner = 1000);

    UploadInitResult begin(long ownerId, std::size_t totalChunks,
                           std::size_t totalBytes);
    UploadChunkResult put(long ownerId, const std::string& uploadId,
                          std::size_t index, const std::string& bytes,
                          const std::string& expectedSha256 = {});
    UploadCompleteResult complete(long ownerId, const std::string& uploadId);
    std::size_t cleanupExpired(std::int64_t nowMs,
                               std::int64_t maxAgeMs = 24LL * 60LL * 60LL * 1000LL);
    std::size_t cleanupOwner(long ownerId);
    std::vector<StoredFileInfo> listOwnerFiles(long ownerId);
    bool ownerOwnsFile(long ownerId, const std::string& fileUrl);
    bool removeOwnerFile(long ownerId, const std::string& fileUrl,
                         std::string& error);

private:
    struct Manifest {
        long ownerId = 0;
        std::size_t totalChunks = 0;
        std::size_t totalBytes = 0;
        std::int64_t createdAtMs = 0;
        std::size_t receivedBytes = 0;
        std::vector<bool> received;
    };

    std::filesystem::path resourceRoot_;
    std::filesystem::path uploadRoot_;
    std::filesystem::path fileRoot_;
    std::filesystem::path fileMetadataRoot_;
    std::size_t maxUploadBytes_;
    std::size_t maxChunkBytes_;
    std::size_t maxActiveUploadsPerOwner_;
    std::size_t maxStoredBytesPerOwner_;
    std::size_t maxStoredFilesPerOwner_;
    std::mutex mutex_;

    bool validUploadId(const std::string& uploadId) const;
    std::filesystem::path uploadDir(const std::string& uploadId) const;
    std::filesystem::path manifestPath(const std::string& uploadId) const;
    bool loadManifest(const std::string& uploadId, Manifest& out,
                      std::string& error) const;
    bool saveManifest(const std::string& uploadId, const Manifest& manifest,
                      std::string& error) const;
};

} // namespace sttveil
