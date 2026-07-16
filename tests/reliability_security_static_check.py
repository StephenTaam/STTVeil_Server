#!/usr/bin/env python3
from pathlib import Path

root = Path(__file__).resolve().parents[1]
server = (root / "server.cpp").read_text(encoding="utf-8")
state = (root / "src" / "state_store.cpp").read_text(encoding="utf-8")
upload = (root / "src" / "upload_store.cpp").read_text(encoding="utf-8")
config = (root / "config" / "service.example.conf").read_text(encoding="utf-8")
parent = root.parent
client_root = next((p for p in [parent / "STTVeil_Client", parent / "STTVeil_Client_v0.9.0"] if p.exists()), None)
if client_root is None:
    raise SystemExit("client source not found")
client_html = (client_root / "index.html").read_text(encoding="utf-8")
client_js = (client_root / "app.js").read_text(encoding="utf-8")
client = client_html + "\n" + client_js

checks = {
    "disconnect keeps resumable session": "g_state.detachSession(fd" in server,
    "resume grace is configurable": "auth.resume_grace_seconds" in config and "resume_grace_seconds" in server,
    "resume token rotation": "rotateSessionToken" in server and "rotate_token_on_resume" in config,
    "explicit logout revokes token": '"logout"' in server and "g_state.removeSession(inf.fd)" in server,
    "http auth uses immutable snapshot": 'inf.ctx["auth_session"]' in server and "requestUser(HttpRequestInformation" in server,
    "password change revokes all devices": "password_changed" in server and "revokeAndCloseUserSessions" in server,
    "account deletion rechecks password under lock": "deletingUserLock" in server and "password_hash=:hash FOR UPDATE" in server,
    "unknown websocket input is rejected": '"unknown_message_type"' in server,
    "file message URL is local-only": "isValidEncryptedFileUrl" in server,
    "chunk hash is mandatory": "chunk_hash_required" in upload and "chunk_hash_mismatch" in upload,
    "upload bytes are exact": "manifest.receivedBytes != manifest.totalBytes" in upload,
    "upload quotas are configured": "max_active_uploads_per_user" in config and "max_storage_bytes_per_user" in config,
    "expired detached sessions are cleaned": "cleanupExpiredSessions" in state and "detached_expires_at_ms" in state,
    "client storage is account scoped": "scopedStorageKey" in client,
    "client handles revoked sessions": "session_revoked" in client,
    "client clears password input": '$("password").value = ""' in client,
    "client does not log secrets by default": "const DEBUG_LOGS = false" in client,
    "client sends explicit logout": 'type:"logout"' in client or 'type: "logout"' in client,
    "client rejects external encrypted file URLs": "validEncryptedFilePath" in client,
    "login challenge does not enumerate users": "fake login challenge" in server,
    "sensitive routes have path limits": 'setPathLimit("/register",5,60)' in server and 'setPathLimit("login",10,60)' in server,
    "registration reads insert id before cursor exhaustion": "while (idCmd.FetchNext())" not in server,
    "avatar paths are assigned through DOM properties": "normalizedAvatarPath" in client and '<img src="${avatar}"' not in client,
    "startup aborts on partial cache load": "if(!loadData())" in server and "数据缓存导入不完整" in server,
    "display name does not mutate login username": "UPDATE t_user SET display_name" in server and "UPDATE t_user SET username" not in server,
    "friend mutations are serialized": "g_friendMutationMutex" in server and server.count("friendMutationLock(g_friendMutationMutex)") == 4,
    "external JavaScript and CSP": "<script src=\"app.js\" defer></script>" in client_html and "script-src 'self'" in client_html,
}
failed = [name for name, ok in checks.items() if not ok]
if failed:
    raise SystemExit("reliability/security checks failed: " + ", ".join(failed))
print(f"reliability/security static checks passed ({len(checks)}/{len(checks)})")
