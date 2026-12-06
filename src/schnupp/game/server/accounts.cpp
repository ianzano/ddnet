#include "accounts.h"

#include "discord_chat_bridge.h"

#include <base/log.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/server/databases/connection.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <game/server/entities/character.h>
#include <game/server/gamecontext.h>
#include <game/server/player.h>
#include <game/server/score.h>

#include <sqlite3.h>

#include <algorithm>
#include <string_view>
#include <utility>

namespace
{
	constexpr int CODE_LIFETIME = 120;
	constexpr int MAX_HISTORY_QUERIES = 4;

	class CStatement
	{
		sqlite3_stmt *m_pStatement = nullptr;
		int m_PrepareResult;

	public:
		CStatement(sqlite3 *pDb, const char *pSql)
		{
			m_PrepareResult = sqlite3_prepare_v2(pDb, pSql, -1, &m_pStatement, nullptr);
			if(m_PrepareResult != SQLITE_OK && m_PrepareResult != SQLITE_BUSY && m_PrepareResult != SQLITE_LOCKED)
				log_error("accounts", "Could not prepare account query: %s", sqlite3_errmsg(pDb));
		}

		~CStatement() { sqlite3_finalize(m_pStatement); }
		CStatement(const CStatement &) = delete;
		CStatement &operator=(const CStatement &) = delete;

		void Bind(int Index, const char *pValue)
		{
			if(m_pStatement)
				sqlite3_bind_text(m_pStatement, Index, pValue, -1, SQLITE_TRANSIENT);
		}

		int Step() { return m_pStatement ? sqlite3_step(m_pStatement) : m_PrepareResult; }
		const char *Text(int Column)
		{
			return reinterpret_cast<const char *>(sqlite3_column_text(m_pStatement, Column));
		}
	};

	bool ValidName(const char *pName)
	{
		const std::string_view Name(pName);
		if(Name.empty() || Name.size() >= MAX_NAME_LENGTH ||
			str_startswith_nocase(pName, "Guest_"))
			return false;

		return std::all_of(Name.begin(), Name.end(), [](char Ch) {
			return (Ch >= 'a' && Ch <= 'z') || (Ch >= 'A' && Ch <= 'Z') ||
			       (Ch >= '0' && Ch <= '9') || Ch == '_' || Ch == '-';
		});
	}
}

struct CAccounts::CHistoryResult : ISqlResult
{
	bool m_Found = false;
	bool m_CheckedPrimary = false;
	bool m_CheckedBackup = false;

	struct CRequest : ISqlData
	{
		CRequest(const std::shared_ptr<CHistoryResult> &pResult, const char *pName) :
			ISqlData(pResult), m_Name(pName) {}

		std::string m_Name;
	};

	// Check the authoritative score database and, when configured, the SQLite
	// backup. The pool runs BACKUP_FIRST before NORMAL for the same request.
	static bool Check(IDbConnection *pDb, const ISqlData *pData, Write Phase, char *pError, int ErrorSize)
	{
		if(Phase != NORMAL && Phase != BACKUP_FIRST)
			return false;
		const auto &Name = static_cast<const CRequest *>(pData)->m_Name;
		auto &Result = *static_cast<CHistoryResult *>(pData->m_pResult.get());
		const char *pPrefix = pDb->GetPrefix();
		const std::string SaveName = "\n" + Name + "\t";
		const auto CheckTables = [&](const char *pSuffix) {
			char aSql[1024];
			str_format(aSql, sizeof(aSql),
				"SELECT EXISTS (SELECT 1 FROM %s_race%s WHERE LOWER(Name)=LOWER(?))"
				" OR EXISTS (SELECT 1 FROM %s_teamrace%s WHERE LOWER(Name)=LOWER(?))"
				" OR EXISTS (SELECT 1 FROM %s_points WHERE LOWER(Name)=LOWER(?))"
				" OR EXISTS (SELECT 1 FROM %s_saves%s WHERE INSTR(LOWER(Savegame), LOWER(?)) > 0)",
				pPrefix, pSuffix, pPrefix, pSuffix, pPrefix, pPrefix, pSuffix);
			if(!pDb->PrepareStatement(aSql, pError, ErrorSize))
				return false;
			for(int Index = 1; Index <= 3; ++Index)
				pDb->BindString(Index, Name.c_str());
			pDb->BindString(4, SaveName.c_str());
			bool End;
			if(!pDb->Step(&End, pError, ErrorSize) || End)
				return false;
			Result.m_Found |= pDb->GetInt(1) != 0;
			return true;
		};

		if(Phase == BACKUP_FIRST)
			return Result.m_CheckedBackup = CheckTables("") && CheckTables("_backup");
		return Result.m_CheckedPrimary = CheckTables("");
	}
};

CAccounts::CAccounts(CServer &Server, CDiscordChatBridge &Discord) :
	m_Server(Server),
	m_Discord(Discord)
{
}

CAccounts::~CAccounts()
{
	sqlite3_close(m_pDb);
}

void CAccounts::Init()
{
	char aPath[IO_MAX_PATH_LENGTH];
	m_Server.Storage()->GetCompletePath(IStorage::TYPE_SAVE, "schnupp-accounts.sqlite", aPath, sizeof(aPath));
	const char *pSchema =
		"PRAGMA journal_mode=WAL;"
		"CREATE TABLE IF NOT EXISTS accounts ("
		" name TEXT PRIMARY KEY COLLATE NOCASE NOT NULL,"
		" discord_id TEXT NOT NULL,"
		" ip TEXT NOT NULL);";
	const int Flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
	if(sqlite3_open_v2(aPath, &m_pDb, Flags, nullptr) != SQLITE_OK ||
		sqlite3_exec(m_pDb, pSchema, nullptr, nullptr, nullptr) != SQLITE_OK)
	{
		log_error("accounts", "Could not open account database: %s", m_pDb ? sqlite3_errmsg(m_pDb) : "out of memory");
		sqlite3_close(m_pDb);
		m_pDb = nullptr;
		return;
	}
	log_info("accounts", "Account database: %s", aPath);
}

template<bool Register>
void CAccounts::ConAuthenticate(IConsole::IResult *pResult, void *pUserData)
{
	auto &Game = *static_cast<CGameContext *>(pUserData);
	Game.Accounts().Request(Game, pResult->m_ClientId, pResult->GetString(0), Register);
}

void CAccounts::ConDiscordBotName(IConsole::IResult *pResult, void *pUserData)
{
	char aName[65];
	str_utf8_truncate(aName, sizeof(aName), pResult->GetString(0), sizeof(aName) - 1);
	if(aName[0])
		static_cast<CAccounts *>(pUserData)->m_BotName = aName;
}

void CAccounts::RegisterCommands(CGameContext &Game, IConsole &Console)
{
	Console.Register("register", "s[username]", CFGFLAG_CHAT, ConAuthenticate<true>, &Game, "Register an account via Discord DM");
	Console.Register("login", "s[username]", CFGFLAG_CHAT, ConAuthenticate<false>, &Game, "Log in to an account via Discord DM");
	Console.Register("confirm", "s[discord-username]", CFGFLAG_CHAT, ConConfirm, &Game, "Confirm the Discord user for your registration");
	Console.Register("schnupp_account_discord_bot", "r[name]", CFGFLAG_SERVER, ConDiscordBotName, this, "Discord bot name to show in account instructions");
}

void CAccounts::ConConfirm(IConsole::IResult *pResult, void *pUserData)
{
	auto &Game = *static_cast<CGameContext *>(pUserData);
	auto &Accounts = Game.Accounts();
	const int ClientId = pResult->m_ClientId;
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || !Accounts.m_Server.ClientIngame(ClientId) || !Game.m_apPlayers[ClientId])
		return;
	auto &Session = Accounts.m_aSessions[ClientId];
	if(Session.m_ApprovedDiscordId.empty() || Session.m_Expires <= time_get_impl() ||
		Session.m_ApprovedDiscordName != pResult->GetString(0))
	{
		Game.SendChatTarget(ClientId, "No matching registration confirmation. Check the Discord username shown in game.");
		return;
	}
	Accounts.Complete(Game, ClientId, Session.m_ApprovedDiscordId);
}

bool CAccounts::ReadAccount(const char *pName, CAccount &Account)
{
	if(!m_pDb)
		return false;
	CStatement Query(m_pDb, "SELECT name, discord_id, ip FROM accounts WHERE name=?");
	Query.Bind(1, pName);
	const int Result = Query.Step();
	if(Result == SQLITE_ROW)
		Account = {Query.Text(0), Query.Text(1), Query.Text(2)};
	return Result == SQLITE_ROW || Result == SQLITE_DONE;
}

bool CAccounts::LoggedIn(int ClientId) const
{
	return !m_aSessions[ClientId].m_AccountName.empty();
}

bool CAccounts::NameAvailable(int ClientId, const char *pName)
{
	for(int i = 0; i < MAX_CLIENTS; ++i)
	{
		// Slots retain their account while they reconnect for a map change.
		if(i != ClientId && LoggedIn(i) && str_comp_nocase(m_aSessions[i].m_AccountName.c_str(), pName) == 0)
			return false;
	}
	return m_Server.AccountNameAvailable(ClientId, pName);
}

void CAccounts::Cancel(CSession &Session)
{
	Session.m_Code.clear();
	Session.m_ExpectedDiscordId.clear();
	Session.m_ApprovedDiscordId.clear();
	Session.m_ApprovedDiscordName.clear();
	Session.m_PendingName.clear();
	Session.m_Issued = 0;
	Session.m_Expires = 0;
	Session.m_pHistory.reset();
}

void CAccounts::ResetClient(int ClientId, bool KeepLogin)
{
	CSession &Session = m_aSessions[ClientId];
	Cancel(Session);
	if(!KeepLogin)
	{
		m_Discord.Staff().ResetClient(ClientId);
		Session = {};
	}
}

void CAccounts::SetJoinName(int ClientId, const char *pRequestedName)
{
	CSession &Session = m_aSessions[ClientId];
	Session.m_JoinName = ValidName(pRequestedName) ? pRequestedName : "";
	if(!LoggedIn(ClientId) && !Session.m_JoinName.empty())
	{
		CAccount Account;
		if(ReadAccount(pRequestedName, Account) && Account.m_Name == pRequestedName &&
			Account.m_Ip == m_Server.ClientAddrString(ClientId, false) &&
			NameAvailable(ClientId, pRequestedName))
		{
			Session.m_AccountName = std::move(Account.m_Name);
			if(!m_Server.HasLocalRconAuth(ClientId))
				m_Discord.Staff().SetAccount(ClientId, Account.m_DiscordId);
		}
	}
	if(LoggedIn(ClientId) && NameAvailable(ClientId, Session.m_AccountName.c_str()))
	{
		m_Server.SetClientName(ClientId, Session.m_AccountName.c_str());
		return;
	}
	if(LoggedIn(ClientId))
		m_Discord.Staff().ResetClient(ClientId);
	Session.m_AccountName.clear();

	for(int Offset = 0; Offset < 9000; ++Offset)
	{
		char aName[MAX_NAME_LENGTH];
		str_format(aName, sizeof(aName), "Guest_%04d", 1000 + (ClientId + Offset) % 9000);
		if(NameAvailable(ClientId, aName))
		{
			m_Server.SetClientName(ClientId, aName);
			return;
		}
	}
	m_Server.Kick(ClientId, "No guest name is available.");
}

void CAccounts::RefreshStaff(int ClientId)
{
	if(!m_Discord.Staff().Enabled())
		return;
	CAccount Account;
	if(LoggedIn(ClientId) && !m_Server.HasLocalRconAuth(ClientId) &&
		ReadAccount(m_aSessions[ClientId].m_AccountName.c_str(), Account))
		m_Discord.Staff().SetAccount(ClientId, Account.m_DiscordId);
	else
		m_Discord.Staff().ResetClient(ClientId);
}

bool CAccounts::CanResume(int ClientId, int IncomingId)
{
	if(!LoggedIn(ClientId))
		return true;

	const auto &Name = m_aSessions[ClientId].m_AccountName;
	CAccount Account;
	return m_aSessions[IncomingId].m_JoinName == Name && ReadAccount(Name.c_str(), Account) &&
	       Account.m_Ip == m_Server.ClientAddrString(IncomingId, false);
}

void CAccounts::Request(CGameContext &Game, int ClientId, const char *pName, bool Register)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS || !m_Server.ClientIngame(ClientId) || !Game.m_apPlayers[ClientId])
		return;
	const auto Tell = [&](const char *pMessage) { Game.SendChatTarget(ClientId, pMessage); };
	CSession &Session = m_aSessions[ClientId];
	if(LoggedIn(ClientId))
		return Tell("You are already logged in.");
	if(!m_pDb)
		return Tell("Accounts are currently unavailable.");
	if(!m_Discord.GatewayReady())
		return Tell("The server is disconnected from the Discord Gateway. Please try again later.");
	if(!ValidName(pName))
		return Tell("Use 1-15 letters, digits, underscores or hyphens. The Guest_ prefix is reserved.");
	if(Session.m_pHistory && Session.m_Code.empty())
		return Tell("Your name is still being checked.");
	const int64_t Now = time_get();
	if(Now < Session.m_NextRequest)
		return Tell("Please wait before requesting another code.");
	Session.m_NextRequest = Now + 5 * time_freq();

	CAccount Account;
	if(!ReadAccount(pName, Account))
		return Tell("Accounts are currently unavailable.");
	if(Register && !Account.m_Name.empty())
		return Tell("That name is already registered. Use /login <username>.");
	if(!Register && Account.m_Name.empty())
		return Tell("That account does not exist.");
	const char *pCanonicalName = Register ? pName : Account.m_Name.c_str();
	if(!NameAvailable(ClientId, pCanonicalName))
		return Tell("That name is not available.");

	Cancel(Session);
	Session.m_PendingName = pCanonicalName;
	if(!Register)
		return IssueCode(Game, ClientId, Account.m_DiscordId.c_str());
	if(m_vHistoryQueries.size() >= MAX_HISTORY_QUERIES)
	{
		Cancel(Session);
		return Tell("Registration is busy. Please try again shortly.");
	}
	Session.m_pHistory = std::make_shared<CHistoryResult>();
	m_vHistoryQueries.push_back(Session.m_pHistory);
	m_Server.DbPool()->ExecuteWrite(CHistoryResult::Check,
		std::make_unique<CHistoryResult::CRequest>(Session.m_pHistory, pName), "check historical account name");
}

void CAccounts::IssueCode(CGameContext &Game, int ClientId, const char *pDiscordId)
{
	CSession &Session = m_aSessions[ClientId];
	if(!m_Discord.GatewayReady())
	{
		Cancel(Session);
		Game.SendChatTarget(ClientId, "The server is disconnected from the Discord Gateway. Please try again later.");
		return;
	}
	const int64_t Now = time_get_impl();
	char aCode[5];
	for(int Attempt = 0; Attempt < 32; ++Attempt)
	{
		const int Index = secure_rand_below(m_aCodeExpires.size());
		if(m_aCodeExpires[Index] > Now)
			continue;
		str_format(aCode, sizeof(aCode), "%04d", Index);
		Session.m_Code = aCode;
		Session.m_ExpectedDiscordId = pDiscordId;
		Session.m_Issued = Now;
		Session.m_Expires = Now + CODE_LIFETIME * time_freq();
		m_aCodeExpires[Index] = Session.m_Expires;
		break;
	}
	if(Session.m_Code.empty())
	{
		Cancel(Session);
		Game.SendChatTarget(ClientId, "Could not create a code. Please try again.");
		return;
	}

	char aText[192];
	str_format(aText, sizeof(aText), "Send this code in a DM to %s within 2 minutes: %s", m_BotName.c_str(), aCode);
	CNetMsg_Sv_Chat Msg;
	Msg.m_Team = 0;
	Msg.m_ClientId = -1;
	Msg.m_pMessage = aText;
	m_Server.SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ClientId);
}

void CAccounts::Complete(CGameContext &Game, int ClientId, const std::string &DiscordId)
{
	CSession &Session = m_aSessions[ClientId];
	CAccount Account;
	const auto Name = Session.m_PendingName;
	if(!ReadAccount(Name.c_str(), Account) || !NameAvailable(ClientId, Name.c_str()))
	{
		Cancel(Session);
		Game.SendChatTarget(ClientId, "That name is not available.");
		return;
	}
	const bool Register = Account.m_Name.empty();
	// A registration is only authorized to create a new account. A login can
	// only update the address of the account checked when issuing its code.
	if(Register != static_cast<bool>(Session.m_pHistory) || (!Register && Account.m_DiscordId != DiscordId))
	{
		Cancel(Session);
		Game.SendChatTarget(ClientId, "The account changed. Please request a new code.");
		return;
	}
	{
		CStatement WriteAccount(m_pDb, Register ?
						       "INSERT INTO accounts (ip, name, discord_id) VALUES (?, ?, ?) ON CONFLICT DO NOTHING" :
						       "UPDATE accounts SET ip=? WHERE name=? AND discord_id=?");
		WriteAccount.Bind(1, m_Server.ClientAddrString(ClientId, false));
		WriteAccount.Bind(2, Name.c_str());
		WriteAccount.Bind(3, DiscordId.c_str());
		const int Result = WriteAccount.Step();
		if(Result == SQLITE_BUSY || Result == SQLITE_LOCKED)
			return;
		if(Result != SQLITE_DONE || sqlite3_changes(m_pDb) != 1)
		{
			Cancel(Session);
			Game.SendChatTarget(ClientId, "Could not log in. Please request a new code.");
			return;
		}
	}

	if(!m_Server.HasLocalRconAuth(ClientId))
		m_Discord.Staff().SetAccount(ClientId, DiscordId);
	Cancel(Session);
	Session.m_AccountName = Name;
	if(CCharacter *pCharacter = Game.GetPlayerChar(ClientId))
	{
		pCharacter->m_AccountRankedRun = false;
		pCharacter->m_AccountRankedTeam = false;
		if(pCharacter->m_DDRaceState == ERaceState::STARTED)
			Game.SendChatTarget(ClientId, "Your current run is unranked. Start a new run to record a time.");
	}
	m_Server.SetClientName(ClientId, Name.c_str());
	m_Server.ExpireServerInfo();
	Game.SendRename7(ClientId);
	Game.m_apPlayers[ClientId]->m_ScoreQueryResult.reset();
	Game.Score()->PlayerData(ClientId)->Reset();
	m_Server.SetClientScore(ClientId, std::nullopt);
	Game.Score()->LoadPlayerData(ClientId);
	Game.SendChatTarget(ClientId, Register ? "Account registered. You are logged in." : "You are logged in.");
}

void CAccounts::Tick(CGameContext &Game)
{
	const int64_t Now = time_get();
	if(!m_pDb || Now < m_NextPoll)
		return;
	m_NextPoll = Now + time_freq() / 2;
	std::erase_if(m_vHistoryQueries, [](const auto &pResult) { return pResult->m_Completed.load(); });

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		CSession &Session = m_aSessions[ClientId];
		if(!Game.m_apPlayers[ClientId] || !m_Server.ClientIngame(ClientId))
			continue;
		if(Session.m_Code.empty() && Session.m_pHistory && Session.m_pHistory->m_Completed.load())
		{
			const CHistoryResult &Result = *Session.m_pHistory;
			const bool CheckBackup = m_Server.Config()->m_SvUseSql && m_Server.Config()->m_SvSqliteFile[0];
			if(Result.m_CheckedPrimary && (!CheckBackup || Result.m_CheckedBackup) && !Result.m_Found)
				IssueCode(Game, ClientId, "");
			else
			{
				const bool NameReserved = Result.m_Found;
				Cancel(Session);
				Game.SendChatTarget(ClientId, NameReserved ? "That name is reserved by existing scores or saves." :
									     "Could not check existing names. Please try again later.");
			}
		}
		if(Session.m_Expires && Session.m_Expires <= Now)
		{
			Cancel(Session);
			Game.SendChatTarget(ClientId, "Your Discord code expired. Request a new one with /register or /login.");
		}
		else if(!Session.m_pHistory && !Session.m_ApprovedDiscordId.empty())
			Complete(Game, ClientId, Session.m_ApprovedDiscordId);
	}

	CDiscordChatBridge::CAccountCode Message;
	for(int i = 0; i < 16 && m_Discord.TakeAccountCode(Message); ++i)
	{
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			auto &Session = m_aSessions[ClientId];
			if(Session.m_Code != Message.m_Code || Message.m_Received < Session.m_Issued ||
				Session.m_Expires <= Now || !Session.m_ApprovedDiscordId.empty() ||
				!Game.m_apPlayers[ClientId] || !m_Server.ClientIngame(ClientId))
				continue;

			if(!Session.m_ExpectedDiscordId.empty() && Session.m_ExpectedDiscordId != Message.m_DiscordId)
				break;
			Session.m_ApprovedDiscordId = Message.m_DiscordId;
			if(!Session.m_pHistory)
				Complete(Game, ClientId, Session.m_ApprovedDiscordId);
			else
			{
				Session.m_ApprovedDiscordName = Message.m_DiscordName;
				char aMessage[160];
				str_format(aMessage, sizeof(aMessage), "Discord user %s sent your code. If this is your account, type /confirm %s.",
					Session.m_ApprovedDiscordName.c_str(), Session.m_ApprovedDiscordName.c_str());
				Game.SendChatTarget(ClientId, aMessage);
			}
			break;
		}
	}
}
