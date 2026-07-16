#include "sttveil/protocol.h"
#include "sttveil/security.h"
#include "sttveil/state_store.h"
#include "sttveil/upload_store.h"

#include <cassert>
#include <filesystem>
#include <iostream>

int main() {
    using namespace sttveil;

    assert(isAllowedMessageKind("text"));
    assert(isAllowedMessageKind("image"));
    assert(!isAllowedMessageKind("image'"));
    assert(isValidEncryptedFileUrl("/resources/files/file_abc-123.bin"));
    assert(!isValidEncryptedFileUrl("https://evil.example/file.bin"));
    assert(!isValidEncryptedFileUrl("/resources/files/../secret"));
    assert(!isValidEncryptedFileUrl("/resources/files/a/b.bin"));
    assert(isValidClientMessageId("msg-12345678"));
    assert(!isValidClientMessageId("bad id"));
    assert(clampPageLimit(9999) == 500);
    assert(normalizeClientTimestamp(1, 1000000, 100) == 1000000);
    assert(redactSecret("abcdefghijklmnopqrstuvwxyz") == "***uvwxyz");
    assert(constantTimeEqual("abc", "abc"));
    assert(!constantTimeEqual("abc", "abd"));
    assert(sha256Hex("abc") ==
           "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    const auto randomSalt = randomBase64(16);
    assert(randomSalt.size() == 24);
    assert(randomSalt != randomBase64(16));
    assert(hmacSha256Base64("a2V5", "The quick brown fox jumps over the lazy dog") ==
           "97yD9DBThCSxMpjmqm+xQ+9NWaFJRhdZl0edvC0aPNg=");
    std::string decoded;
    assert(decodeBase64Strict("YWJj", decoded) && decoded == "abc");
    assert(!decodeBase64Strict("YWJj\n", decoded));
    assert(!decodeBase64Strict("YWJ=", decoded));
    assert(isBase64DecodedSize("YWJj", 3));
    assert(!isBase64DecodedSize("YWJj", 2));
    assert(isBase64DecodedSizeRange("YWJj", 2, 4));
    assert(isValidP256SpkiBase64(
        "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAELWI5NaM6hqzmuNjhUOtNCroOc2PLnSqRCjDLp7au6DM3oAdHz34dLqj94ymLZpgnFl08pXOWV6yYZXTFMBJ1VQ=="));
    assert(!isValidP256SpkiBase64("YWJj"));

    const auto root = std::filesystem::temp_directory_path() / "sttveil-security-test";
    std::filesystem::create_directories(root / "resources/files");
    std::filesystem::path output;
    assert(secureResourcePath(root, "/resources/files/a.bin", "/resources/files/", output));
    assert(!secureResourcePath(root, "/resources/files/../../secret", "/resources/files/", output));
    assert(!secureResourcePath(root, "/resources/files/%2e%2e/secret", "/resources/files/", output));

    RuntimeState state;
    UserSession session;
    session.id = 7;
    session.username = "alice";
    session.token = "token-value";
    session.token_expires_at_ms = unixTimeMilliseconds() + 10000;
    state.registerSession(10, session);
    assert(state.indexForToken("token-value").value() == 10);
    assert(state.onlineIndices(7).size() == 1);
    state.detachSession(10, 5000);
    const auto detached = state.indexForToken("token-value");
    assert(detached.has_value() && *detached < 0);
    assert(state.onlineIndices(7).empty());
    assert(state.sessionSnapshot(*detached).has_value());
    assert(!state.indexForToken("token-value", unixTimeMilliseconds() + 6000).has_value());
    state.removeSession(*detached);
    assert(!state.indexForToken("token-value").has_value());
    session.token = "sparse-fd-token";
    state.registerSession(999999, session);
    assert(state.sessionSnapshot(999999).has_value());
    assert(state.sessions.size() == 1);
    state.removeSession(999999);
    assert(state.sessions.empty());

    RuntimeState deviceState;
    UserSession phone;
    phone.id = 42;
    phone.username = "alice";
    phone.device_id = "phone-device-0001";
    phone.device_name = "Phone";
    phone.token = "phone-token";
    phone.token_expires_at_ms = unixTimeMilliseconds() + 10000;
    deviceState.registerSession(20, phone);
    UserSession laptop = phone;
    laptop.device_id = "laptop-device-0001";
    laptop.device_name = "Laptop";
    laptop.token = "laptop-token";
    deviceState.registerSession(21, laptop);
    assert(deviceState.sessionSnapshotsForUser(42).size() == 2);
    assert(deviceState.rotateSessionToken(20, "phone-token-rotated",
                                          unixTimeMilliseconds() + 20000));
    assert(!deviceState.indexForToken("phone-token").has_value());
    assert(deviceState.indexForToken("phone-token-rotated").value() == 20);
    const auto revoked = deviceState.revokeDeviceSessions(42, "laptop-device-0001");
    assert(revoked.size() == 1 && revoked.front() == 21);
    assert(deviceState.sessionSnapshotsForUser(42).size() == 1);

    const auto uploadRoot = std::filesystem::temp_directory_path() / "sttveil-upload-test";
    std::filesystem::remove_all(uploadRoot);
    ChunkUploadStore uploads(uploadRoot, 1024 * 1024, 1024, 2);
    const auto init = uploads.begin(7, 2, 6);
    assert(init.ok);
    const std::string abcHash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    const std::string defHash = "cb8379ac2098aa165029e3938a51da0bcecfc008fd6795f401178647f96c5b34";
    const auto first = uploads.put(7, init.uploadId, 0, "abc", abcHash);
    assert(first.ok && !first.duplicate && first.receivedChunks == 1);
    const auto duplicate = uploads.put(7, init.uploadId, 0, "abc", abcHash);
    assert(duplicate.ok && duplicate.duplicate);
    const auto mismatch = uploads.put(7, init.uploadId, 0, "abd", abcHash);
    assert(!mismatch.ok);
    const auto incomplete = uploads.complete(7, init.uploadId);
    assert(!incomplete.ok);
    const auto second = uploads.put(7, init.uploadId, 1, "def", defHash);
    assert(second.ok && second.receivedChunks == 2);
    const auto complete = uploads.complete(7, init.uploadId);
    assert(complete.ok && !complete.fileUrl.empty());
    assert(std::filesystem::exists(uploadRoot / complete.fileUrl.substr(1)));
    const auto ownedFiles = uploads.listOwnerFiles(7);
    assert(ownedFiles.size() == 1);
    assert(ownedFiles.front().fileUrl == complete.fileUrl);
    assert(ownedFiles.front().bytes == 6);
    std::string deleteError;
    assert(!uploads.removeOwnerFile(8, complete.fileUrl, deleteError));
    deleteError.clear();
    assert(uploads.removeOwnerFile(7, complete.fileUrl, deleteError));
    assert(uploads.listOwnerFiles(7).empty());
    assert(!std::filesystem::exists(uploadRoot / complete.fileUrl.substr(1)));

    const auto small = uploads.begin(8, 2, 3);
    assert(small.ok);
    assert(uploads.put(8, small.uploadId, 0, "ab",
        "fb8e20fc2e4c3f248c60c39bd652f3c1347298bb977b8b4d5903b85055620603").ok);
    const auto tooLarge = uploads.put(8, small.uploadId, 1, "cd",
        "21e721c35a5823fdb452fa2f9f0a612c74fb952e06927489c6b27a43b817bed4");
    assert(!tooLarge.ok);

    const auto activeA = uploads.begin(9, 1, 1);
    const auto activeB = uploads.begin(9, 1, 1);
    const auto activeC = uploads.begin(9, 1, 1);
    assert(activeA.ok && activeB.ok && !activeC.ok);
    std::filesystem::remove_all(uploadRoot);

    std::filesystem::remove_all(root);
    std::cout << "core tests passed\n";
    return 0;
}
