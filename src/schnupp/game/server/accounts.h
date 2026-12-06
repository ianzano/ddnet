#ifndef SCHNUPP_GAME_SERVER_ACCOUNTS_H
#define SCHNUPP_GAME_SERVER_ACCOUNTS_H

#include "account_store.h"
#include "discord_chat_bridge.h"

#include <engine/console.h>
#include <engine/kernel.h>
#include <engine/shared/protocol.h>

#include <array>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

class CGameContext;
class CServer;

class CAccounts : public IInterface
{
	MACRO_INTERFACE("schnupp-accounts")

public:
	CAccounts(CServer &Server, CDiscordChatBridge &Discord);

	void Init();
	void RegisterCommands(CGameContext &Game, IConsole &Console);
	void ResetClient(int ClientId, bool KeepLogin);
	void SetJoinName(int ClientId, const char *pRequestedName);
	bool JoinCheckPending(int ClientId) const;
	void BeginJoin(CGameContext &Game, int ClientId);
	void RefreshStaff(int ClientId);
	void Tick(CGameContext &Game);
	bool LoggedIn(int ClientId) const;
	bool TakeDiscordMessage(CDiscordChatBridge::CIncomingMessage &Message);
	bool HandleDiscordRcon(const CDiscordChatBridge::CIncomingMessage &Message);
	bool CanResume(int ClientId, int IncomingId);

private:
	struct CHistoryResult;
	using CAccount = CAccountStore::CAccount;
	struct CSession
	{
		std::string m_JoinName;
		std::string m_AccountName;
		std::string m_DiscordId;
		std::string m_PendingName;
		std::string m_Code;
		std::string m_ExpectedDiscordId;
		std::string m_ApprovedDiscordId;
		std::string m_ApprovedDiscordName;
		int64_t m_Issued = 0;
		int64_t m_Expires = 0;
		int64_t m_NextRequest = 0;
		int64_t m_JoinDeadline = 0;
		bool m_RegisterRequest = false;
		std::shared_ptr<CAccountStore::CLookup> m_pJoin;
		std::shared_ptr<CAccountStore::CLookup> m_pRequest;
		std::shared_ptr<CHistoryResult> m_pHistory;
		std::shared_ptr<CAccountStore::CWriteResult> m_pWrite;
	};

	struct CDiscordLookup
	{
		CDiscordChatBridge::CIncomingMessage m_Message;
		std::shared_ptr<CAccountStore::CLookup> m_pResult;
	};

	CServer &m_Server;
	CDiscordChatBridge &m_Discord;
	CAccountStore m_Store;
	std::array<CSession, MAX_CLIENTS> m_aSessions;
	std::vector<std::shared_ptr<CHistoryResult>> m_vHistoryQueries;
	std::deque<CDiscordLookup> m_DiscordLookups;
	std::deque<std::shared_ptr<CAccountStore::CWriteResult>> m_GhostWrites;
	int64_t m_NextPoll = 0;
	std::array<int64_t, 10000> m_aCodeExpires{};
	std::string m_BotName = "the server's Discord bot";

	template<bool Register>
	static void ConAuthenticate(IConsole::IResult *pResult, void *pUserData);
	static void ConDiscordBotName(IConsole::IResult *pResult, void *pUserData);
	static void ConConfirm(IConsole::IResult *pResult, void *pUserData);
	static void ConGhost(IConsole::IResult *pResult, void *pUserData);
	void ApplyGhost(CGameContext &Game, int ClientId, bool Enabled);
	void FinishGhostWrites(CGameContext &Game);
	void Request(CGameContext &Game, int ClientId, const char *pName, bool Register);
	void FinishRequest(CGameContext &Game, int ClientId);
	void CheckJoin(CGameContext &Game, int ClientId, int64_t Now);
	void FinishJoin(CGameContext &Game, int ClientId);
	void ApplyAccount(CGameContext &Game, int ClientId, const CAccount &Account);
	bool NameAvailable(int ClientId, const char *pName);
	void IssueCode(CGameContext &Game, int ClientId, const char *pDiscordId);
	void Complete(CGameContext &Game, int ClientId, const std::string &DiscordId);
	void Finish(CGameContext &Game, int ClientId, const CAccountStore::CWriteResult &Result);
	void Cancel(CSession &Session);
};

#endif
