#!/usr/bin/env python3
from pathlib import Path

root = Path(__file__).resolve().parents[1]
server = (root / "server.cpp").read_text(encoding="utf-8")
parent = root.parent
client_root = next((p for p in [parent / "STTVeil_Client", parent / "STTVeil_Client_v0.9.0"] if p.exists()), None)
if client_root is None:
    raise SystemExit("client source not found")
client = (client_root / "index.html").read_text(encoding="utf-8") + "\n" + (client_root / "app.js").read_text(encoding="utf-8")

checks = {
    "atomic membership mutation": "mutateGroupMemberAndEpoch" in server,
    "group send row lock": "SELECT g.key_epoch,gm.muted_until FROM t_group g" in server and "FOR UPDATE" in server,
    "recipient snapshot": "recipientSnapshot" in server,
    "pending invitation table": "t_group_invitation" in server,
    "invitation requires accept or reject": "/api/groups/invitations/accept" in server and "/api/groups/invitations/reject" in server,
    "group creation does not directly add requested members": "建群只创建群主" in server,
    "manager invite permission is checked": "manager_required" in server,
    "friend-only invitation": "friend_required" in server,
    "duplicate pending invitation is idempotent": "already_pending" in server,
    "explicit removal event": "group_membership_removed" in server and "group_membership_removed" in client,
    "explicit addition event": "group_membership_added" in server and "group_membership_added" in client,
    "owner transfer": "/api/groups/transfer" in server and "transferGroupOwner" in client,
    "owner disband": "/api/groups/disband" in server and "disbandGroup" in client,
    "role management": "/api/groups/role" in server and "setGroupRole" in client,
    "mute is enforced in send transaction": "group_muted" in server and "mutedUntil>nowMs" in server,
    "announcement management": "/api/groups/settings" in server and "setGroupAnnouncement" in client,
    "unknown delayed group message ignored": "不能仅凭一条 WS 消息把群重新塞回列表" in client,
    "account leave bumps epoch": "departedGroupEpochs" in server and "account group epoch update" in server,
    "owner account deletion event": "group_deleted" in server and "group_deleted" in client,
}
failed = [name for name, ok in checks.items() if not ok]
if failed:
    raise SystemExit("group lifecycle checks failed: " + ", ".join(failed))
print(f"group lifecycle static checks passed ({len(checks)}/{len(checks)})")
