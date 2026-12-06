#ifndef SCHNUPP_GAME_SERVER_DISCORD_GATEWAY_H
#define SCHNUPP_GAME_SERVER_DISCORD_GATEWAY_H

#include <atomic>
#include <functional>
#include <string>
#include <string_view>

struct _json_value;

void RunDiscordGateway(const std::string &Token, bool GuildChat, bool GuildStaff, const std::atomic<bool> &Stop, std::atomic<bool> &Ready,
	const std::function<void(const _json_value *)> &OnMessage,
	const std::function<void(std::string_view, const _json_value *)> &OnStaffEvent,
	const std::function<std::string()> &TakeStaffRequest);

#endif
