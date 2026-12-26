# pon-lobby

The lobby for Path of Neo's online co-op: room codes, the public room list and quick match. A copy of the Shinobi
port's lobby worker under its own name. **Not deployed.** Deploying is the owner's decision.

Local test (nothing leaves the PC):

    npx wrangler dev --port 8799 --ip 127.0.0.1 --var MATCH_PER_IP:1000
    set PON_LOBBY=http://127.0.0.1:8799

To deploy (once approved), in this folder: `npx wrangler deploy`, then put the printed address in
`PON_DEFAULT_LOBBY` (game/sdk/runtime/app/launcher_lobby.h) and rebuild. It creates a NEW worker `pon-lobby`;
`shinobi-lobby` is not changed. Free plan limits are per account, so both games share the 100,000 requests a day.
