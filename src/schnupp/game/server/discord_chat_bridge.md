# Discord chat bridge

The bridge runs inside the DDNet server and is disabled by default. Add the settings you need to `autoexec_server.cfg`, then restart the server.

```cfg
schnupp_discord_webhook_url "https://discord.com/api/webhooks/WEBHOOK_ID/WEBHOOK_TOKEN"
schnupp_discord_bot_token "BOT_TOKEN"
# Optional. By default the bot reads the webhook's channel.
# schnupp_discord_channel_id "CHANNEL_ID"
# Optional. Override the DDNet community skin directory with another HTTPS directory.
# schnupp_discord_avatar_base_url "https://ddnet.org/skins/skin/community/"
# Optional. Override the name on public server notices.
# schnupp_discord_server_name "DDNet Server"
```

The webhook URL enables DDNet → Discord. The bot token opens a Discord Gateway connection for account DMs. The Gateway also relays chat from the webhook's channel or the channel set by `schnupp_discord_channel_id`. An explicit channel ID allows incoming chat with only the bot token.

Keep the config file containing the webhook URL and bot token out of version control. Invite the bot to the Discord server, give it **View Channel** in the bridged channel, and enable **Message Content Intent** on the application's Bot page. If Discord denies that intent, the server reconnects with account DMs enabled. Restart after enabling the intent to restore the channel relay.

Public DDNet chat appears in Discord under the player's in-game name. The bridge points Discord directly at the player's PNG in the [DDNet community skin directory](https://ddnet.org/skins/skin/community/). These PNGs are raw sprite sheets, so Discord's circular crop may show individual skin parts. Local-only skins need a PNG at the selected HTTPS directory to display. Set `schnupp_discord_avatar_base_url ""` to use the webhook's configured avatar instead. Remove `schnupp_discord_avatar_channel_id` from older configs.

Public server notices appear in italics under `schnupp_discord_server_name`. The default is visually blank. Set the value to `""` to use the webhook's configured name. If Discord rejects the override, the bridge retries with the webhook's name.

Discord text appears in the original client's player chat as `Name: message`. The bridge puts the Discord display name in the virtual player's name field and shortens it to DDNet's name limit. When no client slot is free, the server uses system chat. Players who turn on `/dnd` do not receive the relay. The server logs which channel it is reading and reports token, channel permission, and message content problems.

DDNet receives new messages through Gateway events and resumes the session after a connection loss when Discord allows it. Relay queues are bounded. See [DDNet accounts](accounts.md) for DM verification.
