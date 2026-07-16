#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sttveil {

struct GroupInfo {
    long id = 0;
    std::string name;
    long owner_id = 0;
    long key_epoch = 1;
};

struct UserSession {
    long fd = -1;
    long id = -1;
    std::string username;
    std::string token;
    std::string avatar_url;
    std::string kty;
    std::string crv;
    std::string spki;
    std::string device_id;
    std::string device_name;
    std::string user_agent;
    std::int64_t created_at_ms = 0;
    std::int64_t last_seen_at_ms = 0;
    std::int64_t token_expires_at_ms = 0;
    std::int64_t detached_expires_at_ms = 0;
    std::string display_name;
};

struct UserInfo {
    long id = 0;
    std::string username;
    std::string avatar_url;
    std::string kty;
    std::string crv;
    std::string spki;
    std::string display_name;
};

class RuntimeState {
public:
    mutable std::recursive_mutex mutex;
    std::unordered_map<long, std::unordered_map<long, long>> readReceipts;
    std::unordered_map<long, std::unordered_map<long, long>> latestMessages;
    std::unordered_map<long, GroupInfo> groupsById;
    std::unordered_map<long, std::unordered_set<long>> groupMembers;
    std::unordered_map<long, std::unordered_set<long>> userGroups;
    std::unordered_map<long, UserSession> sessions;
    std::unordered_map<std::string, long> tokenToIndex;
    std::unordered_map<long, std::unordered_set<long>> userToIndices;
    std::unordered_map<long, long> primaryIndexByUser;
    std::unordered_map<long, UserInfo> usersById;
    std::unordered_map<std::string, UserInfo> usersByName;
    std::unordered_map<long, std::unordered_map<long, int>> relationships;

    RuntimeState();

    std::optional<long> indexForToken(const std::string& token,
                                      std::int64_t nowMs = 0) const;
    std::vector<long> onlineIndices(long userId) const;
    std::optional<UserSession> sessionSnapshot(long index) const;
    std::vector<UserSession> sessionSnapshotsForUser(long userId) const;
    void registerSession(long index, UserSession session);
    void detachSession(long index, std::int64_t resumeGraceMs);
    void removeSession(long index);
    void revokeUserSessions(long userId);
    std::vector<long> revokeDeviceSessions(long userId, const std::string& deviceId);
    bool rotateSessionToken(long index, const std::string& newToken,
                            std::int64_t newExpiresAtMs);
    void touchSession(long index, std::int64_t nowMs = 0);
    std::vector<long> expiredOnlineIndices(std::int64_t nowMs = 0) const;
    std::size_t cleanupExpiredSessions(std::int64_t nowMs = 0);
    void updateSessionUsername(long index, const std::string& username);
    void updateSessionAvatar(long index, const std::string& avatarUrl);

private:
    long nextDetachedIndex_ = -1;
};

} // namespace sttveil
