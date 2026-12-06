# Discord chat bridge

The bridge runs inside the DDNet server and is disabled by default. Add the settings you need to `autoexec_server.cfg`, then restart the server.

```cfg
schnupp_discord_webhook_url "https://discord.com/api/webhooks/WEBHOOK_ID/WEBHOOK_TOKEN"
schnupp_discord_bot_token "BOT_TOKEN"
# Optional. By default the bot reads the webhook's channel.
# schnupp_discord_channel_id "CHANNEL_ID"
# Optional. Grant a Discord role for writing in the bridge channel.
# schnupp_discord_guild_id "GUILD_ID"
# schnupp_discord_bridge_role_id "ROLE_ID"
# Optional. Override the DDNet community skin directory with another HTTPS directory.
# schnupp_discord_avatar_base_url "https://ddnet.org/skins/skin/community/"
# Optional. Override the name on public server notices.
# schnupp_discord_server_name "DDNet Server"
```

The webhook URL enables DDNet → Discord. The bot token opens a Discord Gateway connection for account DMs. The Gateway also relays chat from the webhook's channel or the channel set by `schnupp_discord_channel_id`. An explicit channel ID allows incoming chat with only the bot token.

Keep the config file containing the webhook URL and bot token out of version control. Invite the bot to the Discord server, give it **View Channel** in the bridged channel, and enable **Message Content Intent** on the application's Bot page. If Discord denies that intent, the server reconnects with account DMs enabled. Restart after enabling the intent to restore the channel relay.

To restrict who can write in Discord, create a dedicated bridge role and configure its ID and the Discord server ID. Give the bot **Manage Roles** and place its highest role above the bridge role. In the bridge channel's permissions, deny **Send Messages** for `@everyone`, allow it for the bridge role, and check other role and member overrides for unintentional write access.

The bridge and staff roles share `schnupp_discord_guild_id`. Replace any old `schnupp_discord_bridge_guild_id` and `schnupp_discord_staff_guild_id` settings with one `schnupp_discord_guild_id` line.

Players should join that Discord server before registering in-game. After confirmation, the bot assigns the bridge role. Existing players can obtain it with a Discord-verified `/login <username>`. Use the same login to retry after joining the Discord server or after a permission problem has been fixed. To request a code when nickname and IP would trigger auto-login, join DDNet using a different client nickname first.

Public DDNet chat appears in Discord under the player's in-game name. The bridge points Discord directly at the player's PNG in the [DDNet community skin directory](https://ddnet.org/skins/skin/community/). These PNGs are raw sprite sheets, so Discord's circular crop may show individual skin parts. Local-only skins need a PNG at the selected HTTPS directory to display. Set `schnupp_discord_avatar_base_url ""` to use the webhook's configured avatar instead. Remove `schnupp_discord_avatar_channel_id` from older configs.

Public server notices appear in italics under `schnupp_discord_server_name`. The default is visually blank. Set the value to `""` to use the webhook's configured name. If Discord rejects the override, the bridge retries with the webhook's name.

Discord text appears in player chat under the sender's registered in-game name, even if the player is offline in DDNet. The bridge looks up the Discord user ID and relays messages from uniquely linked accounts. When a bridge role is configured, the sender must also have that role. When no client slot is free, the server uses system chat. Players who turn on `/dnd` do not receive the relay. The server logs which channel it is reading and reports token, channel permission, and message content problems.

The bot registers the native `/rcon` slash command in the configured Discord server at startup. In the bridge channel, select `/rcon` and enter a DDNet command in its `command` field, for example `status` or `kick 7 reason`. Install the bot with the `applications.commands` scope and leave its Interactions Endpoint URL empty so it receives interactions through the Gateway.

Your Discord user needs one of the configured [staff roles](accounts.md#discord-staff-access), a uniquely linked DDNet account and the bridge role if one is configured. You can run commands while disconnected from DDNet. Commands that target a player should use an explicit client ID where the command supports one. The bot returns console output in a private Discord response. Long output can span several messages.

DDNet receives new messages through Gateway events and resumes the session after a connection loss when Discord allows it. Relay queues are bounded. See [DDNet accounts](accounts.md) for DM verification.
