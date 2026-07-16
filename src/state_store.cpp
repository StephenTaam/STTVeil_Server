#include "sttveil/state_store.h"
#include "sttveil/protocol.h"

#include <algorithm>

namespace sttveil {

RuntimeState::RuntimeState() = default;

std::optional<long> RuntimeState::indexForToken(const std::string& token,
                                                std::int64_t nowMs) const {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto tokenIt = tokenToIndex.find(token);
    if (tokenIt == tokenToIndex.end()) return std::nullopt;
    const long index = tokenIt->second;
    const auto sessionIt = sessions.find(index);
    if (sessionIt == sessions.end()) return std::nullopt;
    const auto& session = sessionIt->second;
    const auto current = nowMs > 0 ? nowMs : unixTimeMilliseconds();
    if (session.id <= 0 || session.token != token ||
        (session.token_expires_at_ms > 0 && current >= session.token_expires_at_ms) ||
        (index < 0 && session.detached_expires_at_ms > 0 &&
         current >= session.detached_expires_at_ms)) {
        return std::nullopt;
    }
    return index;
}

std::vector<long> RuntimeState::onlineIndices(long userId) const {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    std::vector<long> result;
    const auto it = userToIndices.find(userId);
    if (it == userToIndices.end()) return result;
    result.reserve(it->second.size());
    for (const long index : it->second) {
        const auto sessionIt = sessions.find(index);
        if (index >= 0 && sessionIt != sessions.end() &&
            sessionIt->second.id == userId && sessionIt->second.fd == index) {
            result.push_back(index);
        }
    }
    return result;
}

std::optional<UserSession> RuntimeState::sessionSnapshot(long index) const {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto it = sessions.find(index);
    if (it == sessions.end() || it->second.id <= 0) return std::nullopt;
    const auto current = unixTimeMilliseconds();
    if ((it->second.token_expires_at_ms > 0 && current >= it->second.token_expires_at_ms) ||
        (index < 0 && it->second.detached_expires_at_ms > 0 &&
         current >= it->second.detached_expires_at_ms)) {
        return std::nullopt;
    }
    return it->second;
}


std::vector<UserSession> RuntimeState::sessionSnapshotsForUser(long userId) const {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    std::vector<UserSession> result;
    const auto now = unixTimeMilliseconds();
    for (const auto& entry : sessions) {
        const auto& session = entry.second;
        if (session.id != userId) continue;
        if (session.token_expires_at_ms > 0 && now >= session.token_expires_at_ms) continue;
        if (entry.first < 0 && session.detached_expires_at_ms > 0 &&
            now >= session.detached_expires_at_ms) continue;
        result.push_back(session);
    }
    std::sort(result.begin(), result.end(), [](const UserSession& a, const UserSession& b) {
        if (a.last_seen_at_ms != b.last_seen_at_ms) return a.last_seen_at_ms > b.last_seen_at_ms;
        return a.created_at_ms > b.created_at_ms;
    });
    return result;
}

void RuntimeState::registerSession(long index, UserSession session) {
    if (index < 0) return;
    std::lock_guard<std::recursive_mutex> lock(mutex);
    removeSession(index);
    if (!session.token.empty()) {
        const auto oldToken = tokenToIndex.find(session.token);
        if (oldToken != tokenToIndex.end() && oldToken->second != index) {
            removeSession(oldToken->second);
        }
    }
    session.fd = index;
    session.detached_expires_at_ms = 0;
    const auto now = unixTimeMilliseconds();
    if (session.created_at_ms <= 0) session.created_at_ms = now;
    session.last_seen_at_ms = now;
    sessions[index] = session;
    if (!session.token.empty()) tokenToIndex[session.token] = index;
    if (session.id > 0) {
        userToIndices[session.id].insert(index);
        primaryIndexByUser[session.id] = index;
    }
}

void RuntimeState::detachSession(long index, std::int64_t resumeGraceMs) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto sessionIt = sessions.find(index);
    if (sessionIt == sessions.end()) return;
    UserSession session = sessionIt->second;
    if (index < 0 || session.token.empty() || resumeGraceMs <= 0) {
        removeSession(index);
        return;
    }
    const auto now = unixTimeMilliseconds();
    if (session.token_expires_at_ms > 0 && now >= session.token_expires_at_ms) {
        removeSession(index);
        return;
    }

    if (session.id > 0) {
        const auto userIt = userToIndices.find(session.id);
        if (userIt != userToIndices.end()) {
            userIt->second.erase(index);
            if (userIt->second.empty()) {
                userToIndices.erase(userIt);
                primaryIndexByUser.erase(session.id);
            } else {
                const auto primaryIt = primaryIndexByUser.find(session.id);
                if (primaryIt != primaryIndexByUser.end() && primaryIt->second == index) {
                    primaryIt->second = *userIt->second.begin();
                }
            }
        }
    }
    sessions.erase(sessionIt);

    long detachedIndex = nextDetachedIndex_--;
    while (detachedIndex >= 0 || sessions.count(detachedIndex) != 0) {
        detachedIndex = nextDetachedIndex_--;
    }
    session.fd = -1;
    session.detached_expires_at_ms = now + resumeGraceMs;
    if (session.token_expires_at_ms > 0) {
        session.detached_expires_at_ms = std::min(
            session.detached_expires_at_ms, session.token_expires_at_ms);
    }
    sessions[detachedIndex] = session;
    tokenToIndex[session.token] = detachedIndex;
}

void RuntimeState::removeSession(long index) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto sessionIt = sessions.find(index);
    if (sessionIt == sessions.end()) return;
    const auto session = sessionIt->second;
    if (!session.token.empty()) {
        const auto tokenIt = tokenToIndex.find(session.token);
        if (tokenIt != tokenToIndex.end() && tokenIt->second == index) tokenToIndex.erase(tokenIt);
    }
    if (session.id > 0 && index >= 0) {
        const auto userIt = userToIndices.find(session.id);
        if (userIt != userToIndices.end()) {
            userIt->second.erase(index);
            if (userIt->second.empty()) {
                userToIndices.erase(userIt);
                primaryIndexByUser.erase(session.id);
            } else {
                const auto primaryIt = primaryIndexByUser.find(session.id);
                if (primaryIt != primaryIndexByUser.end() && primaryIt->second == index) {
                    primaryIt->second = *userIt->second.begin();
                }
            }
        }
    }
    sessions.erase(sessionIt);
}

void RuntimeState::revokeUserSessions(long userId) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    std::vector<long> indices;
    for (const auto& entry : sessions) {
        if (entry.second.id == userId) indices.push_back(entry.first);
    }
    for (const long index : indices) removeSession(index);
}


std::vector<long> RuntimeState::revokeDeviceSessions(long userId, const std::string& deviceId) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    std::vector<long> indices;
    if (deviceId.empty()) return indices;
    for (const auto& entry : sessions) {
        if (entry.second.id == userId && entry.second.device_id == deviceId) {
            indices.push_back(entry.first);
        }
    }
    for (const long index : indices) removeSession(index);
    return indices;
}

bool RuntimeState::rotateSessionToken(long index, const std::string& newToken,
                                      std::int64_t newExpiresAtMs) {
    if (newToken.empty()) return false;
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto it = sessions.find(index);
    if (it == sessions.end() || it->second.id <= 0) return false;
    const auto existing = tokenToIndex.find(newToken);
    if (existing != tokenToIndex.end() && existing->second != index) return false;
    if (!it->second.token.empty()) {
        const auto old = tokenToIndex.find(it->second.token);
        if (old != tokenToIndex.end() && old->second == index) tokenToIndex.erase(old);
    }
    it->second.token = newToken;
    it->second.token_expires_at_ms = newExpiresAtMs;
    it->second.last_seen_at_ms = unixTimeMilliseconds();
    tokenToIndex[newToken] = index;
    return true;
}

void RuntimeState::touchSession(long index, std::int64_t nowMs) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto it = sessions.find(index);
    if (it == sessions.end()) return;
    it->second.last_seen_at_ms = nowMs > 0 ? nowMs : unixTimeMilliseconds();
}

std::vector<long> RuntimeState::expiredOnlineIndices(std::int64_t nowMs) const {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto current = nowMs > 0 ? nowMs : unixTimeMilliseconds();
    std::vector<long> result;
    for (const auto& entry : sessions) {
        if (entry.first < 0) continue;
        const auto& session = entry.second;
        if (session.token_expires_at_ms > 0 && current >= session.token_expires_at_ms)
            result.push_back(entry.first);
    }
    return result;
}

std::size_t RuntimeState::cleanupExpiredSessions(std::int64_t nowMs) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto current = nowMs > 0 ? nowMs : unixTimeMilliseconds();
    std::vector<long> expired;
    for (const auto& entry : sessions) {
        const auto& session = entry.second;
        if ((session.token_expires_at_ms > 0 && current >= session.token_expires_at_ms) ||
            (entry.first < 0 && session.detached_expires_at_ms > 0 &&
             current >= session.detached_expires_at_ms)) {
            expired.push_back(entry.first);
        }
    }
    for (const long index : expired) removeSession(index);
    return expired.size();
}

void RuntimeState::updateSessionUsername(long index, const std::string& username) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto it = sessions.find(index);
    if (it != sessions.end()) it->second.username = username;
}

void RuntimeState::updateSessionAvatar(long index, const std::string& avatarUrl) {
    std::lock_guard<std::recursive_mutex> lock(mutex);
    const auto it = sessions.find(index);
    if (it != sessions.end()) it->second.avatar_url = avatarUrl;
}

} // namespace sttveil
