#include "sttveil/upload_store.h"
#include "sttveil/protocol.h"
#include "sttveil/security.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

namespace sttveil {
namespace {


bool atomicWrite(const std::filesystem::path& path, const std::string& bytes) {
    const auto temp = path.string() + ".tmp";
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) return false;
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        output.flush();
        if (!output.good()) return false;
    }
    std::error_code error;
    std::filesystem::rename(temp, path, error);
    if (!error) return true;
    std::filesystem::remove(path, error);
    error.clear();
    std::filesystem::rename(temp, path, error);
    return !error;
}

} // namespace

ChunkUploadStore::ChunkUploadStore(std::filesystem::path resourceRoot,
                                   std::size_t maxUploadBytes,
                                   std::size_t maxChunkBytes,
                                   std::size_t maxActiveUploadsPerOwner,
                                   std::size_t maxStoredBytesPerOwner,
                                   std::size_t maxStoredFilesPerOwner)
    : resourceRoot_(std::move(resourceRoot)),
      uploadRoot_(resourceRoot_ / "uploads"),
      fileRoot_(resourceRoot_ / "resources" / "files"),
      fileMetadataRoot_(resourceRoot_ / "file_metadata"),
      maxUploadBytes_(maxUploadBytes),
      maxChunkBytes_(maxChunkBytes),
      maxActiveUploadsPerOwner_(std::max<std::size_t>(1, maxActiveUploadsPerOwner)),
      maxStoredBytesPerOwner_(std::max(maxUploadBytes_, maxStoredBytesPerOwner)),
      maxStoredFilesPerOwner_(std::max<std::size_t>(1, maxStoredFilesPerOwner)) {
    std::error_code error;
    std::filesystem::create_directories(uploadRoot_, error);
    std::filesystem::create_directories(fileRoot_, error);
    std::filesystem::create_directories(fileMetadataRoot_, error);
}

bool ChunkUploadStore::validUploadId(const std::string& uploadId) const {
    if (uploadId.size() < 12 || uploadId.size() > 128) return false;
    return std::all_of(uploadId.begin(), uploadId.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-';
    });
}

std::filesystem::path ChunkUploadStore::uploadDir(const std::string& uploadId) const {
    return uploadRoot_ / uploadId;
}
std::filesystem::path ChunkUploadStore::manifestPath(const std::string& uploadId) const {
    return uploadDir(uploadId) / "manifest.txt";
}

bool ChunkUploadStore::loadManifest(const std::string& uploadId, Manifest& out,
                                    std::string& error) const {
    std::ifstream input(manifestPath(uploadId));
    if (!input) { error = "upload_not_found"; return false; }
    std::string line;
    if (!std::getline(input, line)) { error = "upload_manifest_corrupt"; return false; }
    std::istringstream parser(line);
    std::vector<std::string> fields;
    for (std::string field; parser >> field;) fields.push_back(std::move(field));
    if (fields.size() != 5 && fields.size() != 6) {
        error = "upload_manifest_corrupt";
        return false;
    }
    try {
        out.ownerId = std::stol(fields[0]);
        out.totalChunks = static_cast<std::size_t>(std::stoull(fields[1]));
        out.totalBytes = static_cast<std::size_t>(std::stoull(fields[2]));
        out.createdAtMs = std::stoll(fields[3]);
        const std::string& bitmap = fields.back();
        out.receivedBytes = fields.size() == 6
            ? static_cast<std::size_t>(std::stoull(fields[4])) : 0;
        if (out.ownerId <= 0 || out.totalChunks == 0 || out.totalChunks > 4096 ||
            out.totalBytes == 0 || out.totalBytes > maxUploadBytes_ ||
            bitmap.size() != out.totalChunks) {
            error = "upload_manifest_corrupt";
            return false;
        }
        out.received.assign(out.totalChunks, false);
        std::size_t actualBytes = 0;
        for (std::size_t i = 0; i < bitmap.size(); ++i) {
            if (bitmap[i] != '0' && bitmap[i] != '1') {
                error = "upload_manifest_corrupt";
                return false;
            }
            out.received[i] = bitmap[i] == '1';
            if (out.received[i]) {
                std::error_code ec;
                const auto part = uploadDir(uploadId) / (std::to_string(i) + ".part");
                const auto size = std::filesystem::file_size(part, ec);
                if (ec || size == 0 || size > maxChunkBytes_) {
                    error = "upload_manifest_corrupt";
                    return false;
                }
                actualBytes += static_cast<std::size_t>(size);
                if (actualBytes > out.totalBytes || actualBytes > maxUploadBytes_) {
                    error = "upload_size_exceeded";
                    return false;
                }
            }
        }
        if (fields.size() == 6 && out.receivedBytes != actualBytes) {
            error = "upload_manifest_corrupt";
            return false;
        }
        out.receivedBytes = actualBytes;
        return true;
    } catch (...) {
        error = "upload_manifest_corrupt";
        return false;
    }
}

bool ChunkUploadStore::saveManifest(const std::string& uploadId,
                                    const Manifest& manifest,
                                    std::string& error) const {
    std::string bitmap;
    bitmap.reserve(manifest.received.size());
    for (const bool value : manifest.received) bitmap.push_back(value ? '1' : '0');
    std::ostringstream body;
    body << manifest.ownerId << ' ' << manifest.totalChunks << ' ' << manifest.totalBytes
         << ' ' << manifest.createdAtMs << ' ' << manifest.receivedBytes << ' '
         << bitmap << '\n';
    if (!atomicWrite(manifestPath(uploadId), body.str())) {
        error = "upload_manifest_write_failed";
        return false;
    }
    return true;
}

UploadInitResult ChunkUploadStore::begin(long ownerId, std::size_t totalChunks,
                                         std::size_t totalBytes) {
    std::lock_guard<std::mutex> lock(mutex_);
    UploadInitResult result;
    if (ownerId <= 0 || totalChunks == 0 || totalChunks > 4096 ||
        totalBytes == 0 || totalBytes > maxUploadBytes_ ||
        totalChunks > totalBytes) {
        result.error = "invalid_upload_size";
        return result;
    }

    std::size_t activeForOwner = 0;
    std::size_t reservedBytesForOwner = 0;
    std::error_code scanError;
    if (std::filesystem::exists(uploadRoot_)) {
        for (const auto& entry : std::filesystem::directory_iterator(uploadRoot_, scanError)) {
            if (scanError) break;
            if (!entry.is_directory()) continue;
            Manifest existing;
            std::string loadError;
            if (loadManifest(entry.path().filename().string(), existing, loadError) &&
                existing.ownerId == ownerId) {
                ++activeForOwner;
                if (existing.totalBytes > maxStoredBytesPerOwner_ -
                    std::min(reservedBytesForOwner, maxStoredBytesPerOwner_)) {
                    result.error = "storage_quota_exceeded";
                    return result;
                }
                reservedBytesForOwner += existing.totalBytes;
                if (activeForOwner >= maxActiveUploadsPerOwner_) {
                    result.error = "too_many_active_uploads";
                    return result;
                }
            }
        }
    }

    std::size_t storedBytesForOwner = 0;
    std::size_t storedFilesForOwner = 0;
    scanError.clear();
    if (std::filesystem::exists(fileMetadataRoot_)) {
        for (const auto& entry : std::filesystem::directory_iterator(fileMetadataRoot_, scanError)) {
            if (scanError) break;
            if (!entry.is_regular_file()) continue;
            std::ifstream metadata(entry.path());
            long storedOwner = 0;
            metadata >> storedOwner;
            if (storedOwner != ownerId) continue;
            std::string fileName = entry.path().filename().string();
            const std::string suffix = ".owner";
            if (fileName.size() <= suffix.size() ||
                fileName.compare(fileName.size() - suffix.size(), suffix.size(), suffix) != 0) {
                continue;
            }
            fileName.resize(fileName.size() - suffix.size());
            std::error_code sizeError;
            const auto size = std::filesystem::file_size(fileRoot_ / fileName, sizeError);
            if (sizeError) continue;
            ++storedFilesForOwner;
            const auto fileBytes = static_cast<std::size_t>(size);
            if (fileBytes > maxStoredBytesPerOwner_ -
                std::min(storedBytesForOwner, maxStoredBytesPerOwner_)) {
                result.error = "storage_quota_exceeded";
                return result;
            }
            storedBytesForOwner += fileBytes;
        }
    }
    if (storedFilesForOwner >= maxStoredFilesPerOwner_) {
        result.error = "file_count_quota_exceeded";
        return result;
    }
    const std::size_t usedOrReserved = storedBytesForOwner + reservedBytesForOwner;
    if (usedOrReserved > maxStoredBytesPerOwner_ ||
        totalBytes > maxStoredBytesPerOwner_ - usedOrReserved) {
        result.error = "storage_quota_exceeded";
        return result;
    }

    const std::string uploadId = makeOpaqueId("upl_");
    std::error_code error;
    if (!std::filesystem::create_directories(uploadDir(uploadId), error) || error) {
        result.error = "upload_directory_create_failed";
        return result;
    }
    Manifest manifest;
    manifest.ownerId = ownerId;
    manifest.totalChunks = totalChunks;
    manifest.totalBytes = totalBytes;
    manifest.createdAtMs = unixTimeMilliseconds();
    manifest.receivedBytes = 0;
    manifest.received.assign(totalChunks, false);
    if (!saveManifest(uploadId, manifest, result.error)) {
        std::filesystem::remove_all(uploadDir(uploadId), error);
        return result;
    }
    result.ok = true;
    result.uploadId = uploadId;
    return result;
}

UploadChunkResult ChunkUploadStore::put(long ownerId, const std::string& uploadId,
                                        std::size_t index, const std::string& bytes,
                                        const std::string& expectedSha256) {
    std::lock_guard<std::mutex> lock(mutex_);
    UploadChunkResult result;
    if (!validUploadId(uploadId) || bytes.empty() || bytes.size() > maxChunkBytes_) {
        result.error = "invalid_chunk";
        return result;
    }
    if (expectedSha256.size() != 64 ||
        !std::all_of(expectedSha256.begin(), expectedSha256.end(), [](unsigned char c) {
            return std::isxdigit(c) != 0;
        })) {
        result.error = "chunk_hash_required";
        return result;
    }
    Manifest manifest;
    if (!loadManifest(uploadId, manifest, result.error)) return result;
    if (manifest.ownerId != ownerId) { result.error = "upload_owner_mismatch"; return result; }
    if (index >= manifest.totalChunks) { result.error = "chunk_index_out_of_range"; return result; }

    std::string normalized = expectedSha256;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string incomingHash = sha256Hex(bytes);
    if (incomingHash.empty() || !constantTimeEqual(normalized, incomingHash)) {
        result.error = "chunk_hash_mismatch";
        return result;
    }

    const auto path = uploadDir(uploadId) / (std::to_string(index) + ".part");
    if (manifest.received[index]) {
        std::ifstream existing(path, std::ios::binary);
        if (!existing) { result.error = "upload_manifest_corrupt"; return result; }
        std::ostringstream body;
        body << existing.rdbuf();
        const std::string existingBytes = body.str();
        if (existingBytes.size() != bytes.size() ||
            !constantTimeEqual(sha256Hex(existingBytes), normalized)) {
            result.error = "duplicate_chunk_mismatch";
            return result;
        }
        result.ok = true;
        result.duplicate = true;
        result.receivedChunks = static_cast<std::size_t>(
            std::count(manifest.received.begin(), manifest.received.end(), true));
        return result;
    }

    if (bytes.size() > manifest.totalBytes - manifest.receivedBytes ||
        manifest.receivedBytes + bytes.size() > maxUploadBytes_) {
        result.error = "upload_size_exceeded";
        return result;
    }
    if (!atomicWrite(path, bytes)) { result.error = "chunk_write_failed"; return result; }
    manifest.received[index] = true;
    manifest.receivedBytes += bytes.size();
    if (!saveManifest(uploadId, manifest, result.error)) {
        std::error_code removeError;
        std::filesystem::remove(path, removeError);
        return result;
    }
    result.ok = true;
    result.receivedChunks = static_cast<std::size_t>(
        std::count(manifest.received.begin(), manifest.received.end(), true));
    return result;
}

UploadCompleteResult ChunkUploadStore::complete(long ownerId, const std::string& uploadId) {
    std::lock_guard<std::mutex> lock(mutex_);
    UploadCompleteResult result;
    if (!validUploadId(uploadId)) { result.error = "invalid_upload_id"; return result; }
    Manifest manifest;
    if (!loadManifest(uploadId, manifest, result.error)) return result;
    if (manifest.ownerId != ownerId) { result.error = "upload_owner_mismatch"; return result; }
    if (std::find(manifest.received.begin(), manifest.received.end(), false) != manifest.received.end()) {
        result.error = "upload_incomplete";
        return result;
    }
    if (manifest.receivedBytes != manifest.totalBytes) {
        result.error = "upload_size_mismatch";
        return result;
    }

    std::size_t verifiedBytes = 0;
    for (std::size_t i = 0; i < manifest.totalChunks; ++i) {
        std::error_code sizeError;
        const auto size = std::filesystem::file_size(
            uploadDir(uploadId) / (std::to_string(i) + ".part"), sizeError);
        if (sizeError || size == 0 || size > maxChunkBytes_ ||
            size > manifest.totalBytes - verifiedBytes) {
            result.error = "assembled_file_invalid";
            return result;
        }
        verifiedBytes += static_cast<std::size_t>(size);
    }
    if (verifiedBytes != manifest.totalBytes || verifiedBytes > maxUploadBytes_) {
        result.error = "upload_size_mismatch";
        return result;
    }

    const std::string fileName = makeOpaqueId("file_") + ".bin";
    const auto finalPath = fileRoot_ / fileName;
    const auto tempPath = finalPath.string() + ".tmp";
    std::ofstream output(tempPath, std::ios::binary | std::ios::trunc);
    if (!output) { result.error = "file_create_failed"; return result; }
    std::size_t written = 0;
    std::vector<char> buffer(128 * 1024);
    for (std::size_t i = 0; i < manifest.totalChunks; ++i) {
        std::ifstream input(uploadDir(uploadId) / (std::to_string(i) + ".part"), std::ios::binary);
        if (!input) { output.close(); std::filesystem::remove(tempPath); result.error = "chunk_missing"; return result; }
        while (input) {
            input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            const auto count = input.gcount();
            if (count > 0) {
                if (static_cast<std::size_t>(count) > manifest.totalBytes - written) {
                    output.close();
                    std::filesystem::remove(tempPath);
                    result.error = "assembled_file_invalid";
                    return result;
                }
                output.write(buffer.data(), count);
                written += static_cast<std::size_t>(count);
            }
        }
    }
    output.flush();
    if (!output.good() || written != manifest.totalBytes) {
        output.close();
        std::filesystem::remove(tempPath);
        result.error = "assembled_file_invalid";
        return result;
    }
    output.close();
    std::error_code error;
    std::filesystem::rename(tempPath, finalPath, error);
    if (error) { std::filesystem::remove(tempPath); result.error = "file_commit_failed"; return result; }
    const auto metadataPath = fileMetadataRoot_ / (fileName + ".owner");
    std::ostringstream metadata;
    metadata << manifest.ownerId << ' ' << unixTimeMilliseconds() << '\n';
    if (!atomicWrite(metadataPath, metadata.str())) {
        std::filesystem::remove(finalPath, error);
        result.error = "file_metadata_write_failed";
        return result;
    }

    std::filesystem::remove_all(uploadDir(uploadId), error);
    result.ok = true;
    result.fileUrl = "/resources/files/" + fileName;
    return result;
}

std::size_t ChunkUploadStore::cleanupExpired(std::int64_t nowMs, std::int64_t maxAgeMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t removed = 0;
    std::error_code error;
    if (!std::filesystem::exists(uploadRoot_)) return 0;
    for (const auto& entry : std::filesystem::directory_iterator(uploadRoot_, error)) {
        if (error || !entry.is_directory()) continue;
        Manifest manifest;
        std::string loadError;
        const std::string id = entry.path().filename().string();
        if (!loadManifest(id, manifest, loadError) || nowMs - manifest.createdAtMs > maxAgeMs) {
            std::filesystem::remove_all(entry.path(), error);
            if (!error) ++removed;
            error.clear();
        }
    }
    return removed;
}


std::vector<StoredFileInfo> ChunkUploadStore::listOwnerFiles(long ownerId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<StoredFileInfo> out;
    if (ownerId <= 0) return out;
    std::error_code error;
    if (!std::filesystem::exists(fileMetadataRoot_)) return out;
    for (const auto& entry : std::filesystem::directory_iterator(fileMetadataRoot_, error)) {
        if (error) { error.clear(); continue; }
        if (!entry.is_regular_file()) continue;
        std::ifstream metadata(entry.path());
        long storedOwner = 0;
        std::int64_t createdAt = 0;
        metadata >> storedOwner >> createdAt;
        if (storedOwner != ownerId) continue;
        std::string fileName = entry.path().filename().string();
        const std::string suffix = ".owner";
        if (fileName.size() <= suffix.size() ||
            fileName.compare(fileName.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        fileName.resize(fileName.size() - suffix.size());
        const auto filePath = fileRoot_ / fileName;
        const auto size = std::filesystem::file_size(filePath, error);
        if (error) { error.clear(); continue; }
        out.push_back(StoredFileInfo{"/resources/files/" + fileName,
                                     static_cast<std::size_t>(size), createdAt});
    }
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
        return a.createdAtMs > b.createdAtMs;
    });
    return out;
}

bool ChunkUploadStore::ownerOwnsFile(long ownerId, const std::string& fileUrl) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ownerId <= 0 || !isValidEncryptedFileUrl(fileUrl)) return false;
    const std::string prefix = "/resources/files/";
    const std::string fileName = fileUrl.substr(prefix.size());
    std::ifstream metadata(fileMetadataRoot_ / (fileName + ".owner"));
    long storedOwner = 0;
    metadata >> storedOwner;
    if (!metadata || storedOwner != ownerId) return false;
    std::error_code ec;
    return std::filesystem::is_regular_file(fileRoot_ / fileName, ec) && !ec;
}

bool ChunkUploadStore::removeOwnerFile(long ownerId, const std::string& fileUrl,
                                       std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ownerId <= 0 || !isValidEncryptedFileUrl(fileUrl)) {
        error = "invalid_file_url";
        return false;
    }
    const std::string prefix = "/resources/files/";
    const std::string fileName = fileUrl.substr(prefix.size());
    const auto metadataPath = fileMetadataRoot_ / (fileName + ".owner");
    std::ifstream metadata(metadataPath);
    long storedOwner = 0;
    metadata >> storedOwner;
    if (!metadata || storedOwner != ownerId) {
        error = "file_not_found";
        return false;
    }
    std::error_code ec;
    const bool fileRemoved = std::filesystem::remove(fileRoot_ / fileName, ec);
    if (ec) { error = "file_delete_failed"; return false; }
    ec.clear();
    const bool metadataRemoved = std::filesystem::remove(metadataPath, ec);
    if (ec || !metadataRemoved) {
        error = "file_metadata_delete_failed";
        return false;
    }
    if (!fileRemoved) {
        error = "file_not_found";
        return false;
    }
    return true;
}

std::size_t ChunkUploadStore::cleanupOwner(long ownerId) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (ownerId <= 0) return 0;
    std::size_t removed = 0;
    std::error_code error;

    if (std::filesystem::exists(uploadRoot_)) {
        for (const auto& entry : std::filesystem::directory_iterator(uploadRoot_, error)) {
            if (error || !entry.is_directory()) { error.clear(); continue; }
            Manifest manifest;
            std::string loadError;
            const std::string id = entry.path().filename().string();
            if (loadManifest(id, manifest, loadError) && manifest.ownerId == ownerId) {
                std::filesystem::remove_all(entry.path(), error);
                if (!error) ++removed;
                error.clear();
            }
        }
    }

    if (std::filesystem::exists(fileMetadataRoot_)) {
        for (const auto& entry : std::filesystem::directory_iterator(fileMetadataRoot_, error)) {
            if (error || !entry.is_regular_file()) { error.clear(); continue; }
            std::ifstream metadata(entry.path());
            long storedOwner = 0;
            metadata >> storedOwner;
            if (storedOwner != ownerId) continue;
            std::string fileName = entry.path().filename().string();
            const std::string suffix = ".owner";
            if (fileName.size() > suffix.size() &&
                fileName.compare(fileName.size() - suffix.size(), suffix.size(), suffix) == 0) {
                fileName.resize(fileName.size() - suffix.size());
                std::filesystem::remove(fileRoot_ / fileName, error);
                error.clear();
            }
            std::filesystem::remove(entry.path(), error);
            if (!error) ++removed;
            error.clear();
        }
    }
    return removed;
}

} // namespace sttveil
