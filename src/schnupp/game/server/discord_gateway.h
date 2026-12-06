#ifndef SCHNUPP_GAME_SERVER_DISCORD_GATEWAY_H
#define SCHNUPP_GAME_SERVER_DISCORD_GATEWAY_H

#include <atomic>
#include <functional>
#include <string>

struct _json_value;

void RunDiscordGateway(const std::string &Token, bool GuildChat, const std::atomic<bool> &Stop, std::atomic<bool> &Ready, const std::function<void(const _json_value *)> &OnMessage);

#endif
