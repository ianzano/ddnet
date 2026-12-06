#ifndef SCHNUPP_GAME_SERVER_ACCOUNTS_H
#define SCHNUPP_GAME_SERVER_ACCOUNTS_H

#include <engine/console.h>
#include <engine/kernel.h>
#include <engine/shared/protocol.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class CGameContext;
class CDiscordChatBridge;
class CServer;
struct sqlite3;

class CAccounts : public IInterface
{
	MACRO_INTERFACE("schnupp-accounts")

public:
	CAccounts(CServer &Server, CDiscordChatBridge &Discord);
	~CAccounts() override;

	void Init();
	void RegisterCommands(CGameContext &Game, IConsole &Console);
	void ResetClient(int ClientId, bool KeepLogin);
	void SetJoinName(int ClientId, const char *pRequestedName);
	void RefreshStaff(int ClientId);
	void Tick(CGameContext &Game);
	bool LoggedIn(int ClientId) const;
	bool CanResume(int ClientId, int IncomingId);

private:
	struct CHistoryResult;
	struct CAccount
	{
		std::string m_Name;
		std::string m_DiscordId;
		std::string m_Ip;
	};
	struct CSession
	{
		std::string m_JoinName;
		std::string m_AccountName;
		std::string m_PendingName;
		std::string m_Code;
		std::string m_ExpectedDiscordId;
		std::string m_ApprovedDiscordId;
		std::string m_ApprovedDiscordName;
		int64_t m_Issued = 0;
		int64_t m_Expires = 0;
		int64_t m_NextRequest = 0;
		std::shared_ptr<CHistoryResult> m_pHistory;
	};

	CServer &m_Server;
	CDiscordChatBridge &m_Discord;
	sqlite3 *m_pDb = nullptr;
	std::array<CSession, MAX_CLIENTS> m_aSessions;
	std::vector<std::shared_ptr<CHistoryResult>> m_vHistoryQueries;
	int64_t m_NextPoll = 0;
	std::array<int64_t, 10000> m_aCodeExpires{};
	std::string m_BotName = "the server's Discord bot";

	template<bool Register>
	static void ConAuthenticate(IConsole::IResult *pResult, void *pUserData);
	static void ConDiscordBotName(IConsole::IResult *pResult, void *pUserData);
	static void ConConfirm(IConsole::IResult *pResult, void *pUserData);
	void Request(CGameContext &Game, int ClientId, const char *pName, bool Register);
	bool ReadAccount(const char *pName, CAccount &Account);
	bool NameAvailable(int ClientId, const char *pName);
	void IssueCode(CGameContext &Game, int ClientId, const char *pDiscordId);
	void Complete(CGameContext &Game, int ClientId, const std::string &DiscordId);
	void Cancel(CSession &Session);
};

#endif
