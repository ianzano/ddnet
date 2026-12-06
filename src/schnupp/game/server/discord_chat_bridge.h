#ifndef SCHNUPP_GAME_SERVER_DISCORD_CHAT_BRIDGE_H
#define SCHNUPP_GAME_SERVER_DISCORD_CHAT_BRIDGE_H

#include "discord_staff.h"

#include <engine/console.h>
#include <engine/kernel.h>
#include <engine/shared/protocol.h>

#include <generated/protocol.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>

class IServer;
struct _json_value;

class CDiscordChatBridge : public IInterface
{
	MACRO_INTERFACE("discord-chat-bridge")

public:
	struct CIncomingMessage
	{
		std::string m_Name;
		std::string m_Text;
		std::string m_DiscordId;
		std::string m_InteractionToken;
		int m_RconAuthLevel = AUTHED_NO;
		std::chrono::steady_clock::time_point m_RconReceived{};
		uint64_t m_RconAuthEpoch = 0;
	};
	struct CAccountCode
	{
		std::string m_Code;
		std::string m_DiscordId;
		std::string m_DiscordName;
		int64_t m_Received;
	};

private:
	std::string m_WebhookUrl;
	std::string m_ServerNoticeName = "\xe2\xa0\x80"; // U+2800 BRAILLE PATTERN BLANK
	std::string m_AvatarBaseUrl = "https://ddnet.org/skins/skin/community/";
	std::string m_BotToken;
	std::string m_ChannelId;
	std::string m_GuildId;
	std::string m_BridgeRoleId;
	std::string m_StaffModRoleId;
	std::string m_StaffAdminRoleId;
	CDiscordStaff m_Staff;
	std::mutex m_Mutex;
	std::condition_variable m_Wakeup;
	struct CWebhookPost
	{
		std::string m_Payload;
		std::string m_DefaultNamePayload;
	};
	std::deque<CWebhookPost> m_Outbound;
	struct CCommandReply
	{
		std::string m_Token;
		std::string m_Text;
		size_t m_Offset = 0;
	};
	std::deque<CCommandReply> m_CommandReplies;
	std::deque<std::string> m_RegistrationRoles;
	std::deque<CIncomingMessage> m_Inbound;
	std::deque<CAccountCode> m_AccountCodes;
	std::string m_ResolvedChannel;
	std::string m_ApplicationId;
	uint64_t m_RconAuthEpoch = 0;
	bool m_WarnedMissingContent = false;
	std::chrono::steady_clock::time_point m_CodeRateReset{};
	std::unordered_map<std::string, int> m_CodeAttempts;
	bool m_Started = false;
	bool m_SendEnabled = false;
	bool m_ReceiveEnabled = false;
	bool m_AssignRegistrationRole = false;
	std::atomic<bool> m_Stop = false;
	std::atomic<bool> m_GatewayReady = false;
	std::thread m_Worker;
	std::thread m_GatewayWorker;

	struct CChatSlot
	{
		int m_Id = -1;
		int m_FirstSnapshot = -1;
		int m_InfoSequence = -1;
		int m_ChatSequence = -1;
		std::string m_Name;
		std::deque<CIncomingMessage> m_Queue;
	};
	// Game thread only. Snapshot ticks are reset on map changes.
	std::array<CChatSlot, MAX_CLIENTS> m_aChatSlots;

	void Run();
	void OnGatewayMessage(const _json_value *pMessage);
	void OnGatewayEvent(std::string_view Event, const _json_value *pData);
	void OnRconInteraction(const _json_value *pData);
	void QueueMessage(const char *pName, const char *pText, const char *pSkin);

	template<std::string CDiscordChatBridge::*Setting>
	static void ConSetStartupSetting(IConsole::IResult *pResult, void *pUserData);

public:
	~CDiscordChatBridge() override;
	void RegisterCommands(IConsole *pConsole);
	void Start();
	void Shutdown() override;
	void Send(const char *pName, const char *pText, const char *pSkin);
	void SendNotice(const char *pText);
	void QueueCommandReply(const CIncomingMessage &Message, const char *pText);
	bool CanExecuteRcon(const CIncomingMessage &Message);
	bool ReceiveEnabled() const { return m_ReceiveEnabled; }
	bool GatewayReady() const { return m_GatewayReady; }
	bool RegistrationRoleEnabled() const { return m_AssignRegistrationRole; }
	void QueueRegistrationRole(const std::string &DiscordId);
	CDiscordStaff &Staff() { return m_Staff; }
	bool TakeIncoming(CIncomingMessage &Message);
	bool TakeAccountCode(CAccountCode &Code);
	void ResetChatSlots();
	void ResetChatSlot(int ClientId);
	void QueueIncomingChat(int ClientId, const CIncomingMessage &Message);
	void SnapChatSlot(IServer &Server, int ClientId);
	void TickChatSlot(IServer &Server, int ClientId, bool Muted);
};

#endif
