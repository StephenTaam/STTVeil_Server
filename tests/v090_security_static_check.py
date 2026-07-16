#!/usr/bin/env python3
from pathlib import Path

root = Path(__file__).resolve().parents[1]
server = (root / "server.cpp").read_text(encoding="utf-8")
state_h = (root / "include/sttveil/state_store.h").read_text(encoding="utf-8")
upload_h = (root / "include/sttveil/upload_store.h").read_text(encoding="utf-8")
upload_cpp = (root / "src/sttveil/upload_store.cpp").read_text(encoding="utf-8") if (root / "src/sttveil/upload_store.cpp").exists() else (root / "src/upload_store.cpp").read_text(encoding="utf-8")
migration = (root / "migrations/002_upgrade_to_v0.9.0.sql").read_text(encoding="utf-8")
parent = root.parent
client_root = next((p for p in [parent / "STTVeil_Client", parent / "STTVeil_Client_v0.9.0"] if p.exists()), None)
if client_root is None:
    raise SystemExit("client source not found")
html = (client_root / "index.html").read_text(encoding="utf-8")
js = (client_root / "app.js").read_text(encoding="utf-8")
signup_html = (client_root / "resources/signup.html").read_text(encoding="utf-8")
signup_js = (client_root / "resources/signup.js").read_text(encoding="utf-8")

checks = {
    "device metadata migration": "CREATE TABLE IF NOT EXISTS t_device" in migration,
    "security event migration": "CREATE TABLE IF NOT EXISTS t_security_event" in migration,
    "group invitation migration": "CREATE TABLE IF NOT EXISTS t_group_invitation" in migration,
    "display name migration": "ADD COLUMN display_name" in migration,
    "device API": '/api/devices' in server and "sessionSnapshotsForUser" in state_h,
    "single and other device revocation UI": "revokeOtherDevices" in js and "loadDevices" in js,
    "security event UI": "loadSecurityEvents" in js,
    "manual safety-code verification": "safetyCodeForFriend" in js and "VERIFIED_SAFETY_CODES_KEY" in js,
    "strict script CSP": "script-src 'self'" in html and "<script>" not in html,
    "group invitation consent": "respondGroupInvitation" in js and "/api/groups/invitations/accept" in server,
    "owner transfer and disband": "transferGroupOwner" in js and "disbandGroup" in js,
    "admin, mute and announcement": "setGroupRole" in js and "setGroupMute" in js and "setGroupAnnouncement" in js,
    "desktop notification": "Notification.requestPermission" in js and "notifyIncoming" in js,
    "local conversation search": "applyChatSearch" in js,
    "file ownership listing and deletion": "listOwnerFiles" in upload_h and "removeOwnerFile" in upload_cpp and "/api/files/manage" in server,
    "chunk automatic retry": "for(let attempt=0;attempt<4;attempt++)" in js,
    "one-time login proof": "passwordProof" in server and "HMAC-SHA256" in server and "STTVeil login proof v1" in js,
    "authenticated encrypted file download": "canAccessEncryptedFile" in server and "authedFetch" in js,
    "contact block and unblock": "/api/friends/block" in server and "loadBlockedContacts" in js,
    "admin can remove ordinary member": "removeGroupMemberAuthorized" in server and 'group.my_role==="admin"' in js,
    "health and readiness endpoints": '"/healthz"' in server and '"/readyz"' in server,
    "bounded security metadata retention": "security_event_retention_days" in server and "revoked_device_retention_days" in server,
    "registration page obeys CSP": '<script src="./signup.js" defer></script>' in signup_html and "<script>" not in signup_html,
    "new username profile enforced": "isValidNewUsername" in server and "A-Za-z0-9_.-" in signup_js,
    "sensitive operations use one-time reauth": "/api/auth/reauth/challenge" in server and "STTVeil reauth proof v1" in server and "oldPasswordHash" not in server,
    "strict crypto material validation": "isValidP256SpkiBase64" in server and "isBase64DecodedSizeRange" in server,
    "debug routes removed": '"/ping"' not in server and '"/async"' not in server,
    "avatar MIME and nosniff hardening": "publicImageHeaders" in server and 'contentType="image/jpeg"' in server and 'contentType="image/webp"' in server,
    "exact encrypted-file grants": "CREATE TABLE IF NOT EXISTS t_file_grant" in migration and "t_file_grant fg" in server and "LOCATE(:private_url" not in server,
    "runtime database account needs no DDL": "verifyRequiredSchema" in server and "ensureReliableMessageSchema" not in server,
}
failed = [name for name, ok in checks.items() if not ok]
if failed:
    raise SystemExit("v0.9.0 security checks failed: " + ", ".join(failed))
print(f"v0.9.0 security static checks passed ({len(checks)}/{len(checks)})")
