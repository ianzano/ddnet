#ifndef SCHNUPP_GAME_SERVER_DISCORD_CHAT_BRIDGE_H
#define SCHNUPP_GAME_SERVER_DISCORD_CHAT_BRIDGE_H

#include <engine/console.h>
#include <engine/kernel.h>
#include <engine/shared/protocol.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

class IServer;

class CDiscordChatBridge : public IInterface
{
	MACRO_INTERFACE("discord-chat-bridge")

public:
	struct CIncomingMessage
	{
		std::string m_Name;
		std::string m_Text;
	};

private:
	std::string m_WebhookUrl;
	std::string m_ServerNoticeName = "\xe2\xa0\x80"; // U+2800 BRAILLE PATTERN BLANK
	std::string m_AvatarBaseUrl = "https://ddnet.org/skins/skin/community/";
	std::string m_BotToken;
	std::string m_ChannelId;
	std::mutex m_Mutex;
	std::condition_variable m_Wakeup;
	struct CWebhookPost
	{
		std::string m_Payload;
		std::string m_DefaultNamePayload;
	};
	std::deque<CWebhookPost> m_Outbound;
	std::deque<CIncomingMessage> m_Inbound;
	bool m_Started = false;
	bool m_SendEnabled = false;
	bool m_ReceiveEnabled = false;
	std::atomic<bool> m_Stop = false;
	std::thread m_Worker;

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
	bool ReceiveEnabled() const { return m_ReceiveEnabled; }
	bool TakeIncoming(CIncomingMessage &Message);
	void ResetChatSlots();
	void ResetChatSlot(int ClientId);
	void QueueIncomingChat(int ClientId, const CIncomingMessage &Message);
	void SnapChatSlot(IServer &Server, int ClientId);
	void TickChatSlot(IServer &Server, int ClientId, bool Muted);
};

#endif
