# DDNet accounts

The server creates `schnupp-accounts.sqlite` in its save directory and logs the path at startup. Resolve a relative path from the server's working directory. The database contains account names, Discord user IDs, and the most recent IP address verified by Discord for each account. Keep the database and its backups private. Use one account database per DDNet server.

Set the Discord bot token in `autoexec_server.cfg` and restart DDNet. The DDNet server opens one Discord Gateway connection for account DMs and optional chat relay. Players must be able to DM the bot, for example through a mutual Discord server. The DM flow uses the standard Direct Messages intent.

```cfg
schnupp_discord_bot_token "BOT_TOKEN"
schnupp_account_discord_bot "Your Discord Bot"
```

Players join as `Guest_1000` or another available four-digit guest name. Use `/register <username>` to create an account or `/login <username>` to sign in. Send all four digits shown in private in-game chat as a DM to the bot within two minutes, including any leading zero. For registration, check the Discord username shown in-game and use `/confirm <discord-username>` if it is yours. This prevents someone who guesses the short code from linking their Discord ID to your registration. An existing account logs in as soon as its linked Discord user sends the code. Start a new run after signing in to record a time.

On later joins, an exact match for both the configured client nickname and the account's last verified IP signs the player in automatically. A new Discord verification replaces the previous IP. Anyone who shares that public IP and knows the nickname can use the same auto-login.

Wait for `Gateway connected (account DMs...)` in the DDNet server log. If account commands report a disconnected Gateway, check that log and the configured token. Account codes and Discord approvals live in memory and expire on restart.

Account names use 1–15 ASCII letters, digits, underscores or hyphens. Names are unique regardless of case, and the `Guest_` prefix is reserved. Names found in existing solo records, team records, points, or saved team runs are reserved regardless of case. The score database must be available to verify a new name. Existing rankings stay visible. A team record requires every participant to have been signed in at the team start. Legacy team saves still load, but an existing run without recorded login eligibility finishes unranked.

Changing the client nickname in-game has no effect on the server. An original Teeworlds 0.7 client can retain its previous local name display until the next join because 0.7 lacks a local rename message.

## Discord staff access

Enable **Server Members Intent** for the existing bot in the Discord Developer Portal and invite it to the Discord server whose roles you want to use. Set the server ID and role IDs in `autoexec_server.cfg`. Restart after changing these settings.

```cfg
schnupp_discord_staff_guild_id "123456789012345678"
schnupp_discord_staff_mod_role_id "234567890123456789"
schnupp_discord_staff_admin_role_id "345678901234567890"
```

Omit a role ID or set it to `0` to disable that mapping. Omitting both role IDs disables Discord staff access. Each role grants the corresponding DDNet RCON permissions. Choose Discord roles that only trusted staff can assign.

Discord staff access is checked automatically when you sign in, including when nickname and IP match an existing account. Open F2 to use RCON once the check completes. Staff access persists across map changes. Reconnecting checks the roles again.

Anyone who shares the public IP of a staff account and knows its nickname can receive the same Discord-derived RCON rights through auto-login. Leave a staff role mapping disabled if its accounts use an untrusted shared IP.

Role changes take effect as Discord delivers the update. A player with both mapped roles falls back to moderator if the administrator role is removed. Leaving the Discord server or losing the Gateway connection revokes Discord staff access. When the Gateway recovers, roles are checked again for connected players. The local RCON admin password and named RCON keys remain available independently.
