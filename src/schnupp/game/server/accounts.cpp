#include "accounts.h"

#include "discord_chat_bridge.h"

#include <base/log.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/server/databases/connection.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>

#include <generated/protocol.h>

#include <game/server/entities/character.h>
#include <game/server/gamecontext.h>
#include <game/server/gamecontroller.h>
#include <game/server/player.h>
#include <game/server/score.h>
#include <game/server/teams.h>

#include <algorithm>
#include <string_view>
#include <utility>

namespace
{
	constexpr int CODE_LIFETIME = 120;
	constexpr int JOIN_TIMEOUT = 2;
	constexpr int MAX_HISTORY_QUERIES = 4;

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
	m_Discord(Discord),
	m_Store(Server)
{
}

void CAccounts::Init()
{
	m_Store.Init();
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
	Console.Register("ghost", "s[username] i[0|1]", CFGFLAG_SERVER, ConGhost, this, "Enable or disable ghost mode for a DDNet account");
	Console.Register("schnupp_account_discord_bot", "r[name]", CFGFLAG_SERVER, ConDiscordBotName, this, "Discord bot name to show in account instructions");
}

void CAccounts::ConGhost(IConsole::IResult *pResult, void *pUserData)
{
	auto &Accounts = *static_cast<CAccounts *>(pUserData);
	if(!Accounts.m_Server.IsRconAuthedAdmin(pResult->m_ClientId))
	{
		log_info("accounts", "Ghost settings require administrator access.");
		return;
	}
	const char *pName = pResult->GetString(0);
	const int Enabled = pResult->GetInteger(1);
	if(!ValidName(pName) || (Enabled != 0 && Enabled != 1))
	{
		log_info("accounts", "Usage: ghost <username> <0|1>");
		return;
	}
	if(!Accounts.m_Store.Ready() || Accounts.m_GhostWrites.size() >= 16)
	{
		log_info("accounts", "Account settings are busy or unavailable. Try again shortly.");
		return;
	}
	Accounts.m_GhostWrites.push_back(Accounts.m_Store.WriteGhost(pName, Enabled == 1));
	log_info("accounts", "Ghost setting update queued for %s.", pName);
}

void CAccounts::ApplyGhost(CGameContext &Game, int ClientId, bool Enabled)
{
	if(m_Server.IsGhost(ClientId) == Enabled)
		return;

	CPlayer *pPlayer = Game.m_apPlayers[ClientId];
	const bool Ingame = pPlayer && m_Server.ClientIngame(ClientId);
	if(Ingame && !Enabled)
		pPlayer->KillCharacter(WEAPON_GAME, false);
	if(Ingame)
		Game.m_World.RemoveEntitiesFromPlayers(&ClientId, 1);

	m_Server.SetGhost(ClientId, Enabled);
	CGameTeams &Teams = Game.m_pController->Teams();
	Teams.SetGhost(ClientId, Enabled);
	if(!Enabled)
	{
		if(Ingame)
			pPlayer->Respawn();
		return;
	}

	if(!Ingame)
		return;

	pPlayer->m_Moderating = false;
	pPlayer->m_LastWhisperTo = -1;
	Game.m_VoteUpdate = true;
	if(Game.m_VoteCloseTime && Game.m_VoteCreator == ClientId)
		Game.EndVote();
	pPlayer->SetTeam(TEAM_GAME, false);
	Teams.SetForceCharacterTeam(ClientId, g_Config.m_SvTeam == SV_TEAM_FORCED_SOLO ? ClientId : TEAM_FLOCK);
	pPlayer->Respawn();
}

void CAccounts::FinishGhostWrites(CGameContext &Game)
{
	while(!m_GhostWrites.empty() && m_GhostWrites.front()->m_Completed.load())
	{
		const auto pResult = std::move(m_GhostWrites.front());
		m_GhostWrites.pop_front();
		const CAccount &Account = pResult->m_Account;
		if(!pResult->m_Success || !pResult->m_Matched)
		{
			log_info("accounts", "Could not update ghost setting for %s (%s).", Account.m_Name.c_str(), pResult->m_Success ? "account not found" : "database error");
			continue;
		}
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		{
			auto &Session = m_aSessions[ClientId];
			if(Session.m_pJoin && Session.m_pJoin->m_Completed.load() && Session.m_pJoin->m_Account.m_Name == Account.m_Name)
				Session.m_pJoin->m_Account.m_Ghost = Account.m_Ghost;
			if(Session.m_pWrite && Session.m_pWrite->m_Completed.load() && Session.m_pWrite->m_Account.m_Name == Account.m_Name)
				Session.m_pWrite->m_Account.m_Ghost = Account.m_Ghost;
			if(Session.m_AccountName != Account.m_Name || m_Server.IsGhost(ClientId) == Account.m_Ghost)
				continue;

			ApplyGhost(Game, ClientId, Account.m_Ghost);
			const CPlayer *pPlayer = Game.m_apPlayers[ClientId];
			if(!m_Server.ClientIngame(ClientId) || !pPlayer)
				continue;

			char aMessage[MAX_CHAT_LENGTH];
			const char *pName = m_Server.ClientName(ClientId);
			if(Account.m_Ghost)
				str_format(aMessage, sizeof(aMessage), "'%s' has left the game", pName);
			else
				str_format(aMessage, sizeof(aMessage), "'%s' entered and joined the %s", pName, Game.m_pController->GetTeamName(pPlayer->GetTeam()));
			Game.SendChat(-1, TEAM_ALL, aMessage);
		}
		for(auto &Lookup : m_DiscordLookups)
		{
			if(Lookup.m_pResult->m_Completed.load() && Lookup.m_pResult->m_Name == Account.m_Name)
				Lookup.m_pResult->m_Account.m_Ghost = Account.m_Ghost;
		}
		log_info("accounts", "Ghost mode for %s is %s.", Account.m_Name.c_str(), Account.m_Ghost ? "enabled" : "disabled");
	}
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

bool CAccounts::TakeDiscordMessage(CDiscordChatBridge::CIncomingMessage &Message)
{
	while(!m_DiscordLookups.empty() && m_DiscordLookups.front().m_pResult->m_Completed.load())
	{
		auto Lookup = std::move(m_DiscordLookups.front());
		m_DiscordLookups.pop_front();
		if(!Lookup.m_pResult->m_Success || Lookup.m_pResult->m_Name.empty())
		{
			if(Lookup.m_Message.m_RconAuthLevel != AUTHED_NO)
			{
				const char *pReply = Lookup.m_pResult->m_Success ?
							     "Link your Discord account to one DDNet account before using RCON." :
							     "DDNet could not check your linked account. Try again later.";
				m_Discord.QueueCommandReply(Lookup.m_Message, pReply);
			}
			continue;
		}
		if(Lookup.m_Message.m_RconAuthLevel == AUTHED_NO && Lookup.m_pResult->m_Account.m_Ghost)
			continue;
		Message = std::move(Lookup.m_Message);
		Message.m_Name = std::move(Lookup.m_pResult->m_Name);
		return true;
	}
	return false;
}

bool CAccounts::HandleDiscordRcon(const CDiscordChatBridge::CIncomingMessage &Message)
{
	if(Message.m_RconAuthLevel == AUTHED_NO)
		return false;

	if(!m_Discord.CanExecuteRcon(Message))
	{
		m_Discord.QueueCommandReply(Message, "This Discord RCON request expired or access changed. Run the command again.");
		return true;
	}

	const std::string Output = m_Server.ExecuteDiscordRcon(Message.m_RconAuthLevel, Message.m_DiscordId.c_str(), Message.m_Text.c_str());
	m_Discord.QueueCommandReply(Message, Output.c_str());
	return true;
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
		if(i == ClientId)
			continue;
		const auto &Other = m_aSessions[i];
		if((LoggedIn(i) && str_comp_nocase(Other.m_AccountName.c_str(), pName) == 0) ||
			(Other.m_pWrite && str_comp_nocase(Other.m_PendingName.c_str(), pName) == 0))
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
	Session.m_pRequest.reset();
	Session.m_pHistory.reset();
	Session.m_pWrite.reset();
}

void CAccounts::ResetClient(int ClientId, bool KeepLogin)
{
	CSession &Session = m_aSessions[ClientId];
	Cancel(Session);
	Session.m_pJoin.reset();
	Session.m_JoinDeadline = 0;
	if(!KeepLogin)
	{
		m_Server.SetGhost(ClientId, false);
		m_Discord.Staff().ResetClient(ClientId);
		Session = {};
	}
}

void CAccounts::SetJoinName(int ClientId, const char *pRequestedName)
{
	CSession &Session = m_aSessions[ClientId];
	Session.m_JoinName = ValidName(pRequestedName) ? pRequestedName : "";
	if(LoggedIn(ClientId) && NameAvailable(ClientId, Session.m_AccountName.c_str()))
	{
		m_Server.SetClientName(ClientId, Session.m_AccountName.c_str());
		return;
	}
	if(LoggedIn(ClientId))
		m_Discord.Staff().ResetClient(ClientId);
	Session.m_AccountName.clear();
	Session.m_DiscordId.clear();
	m_Server.SetGhost(ClientId, false);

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
	const auto &Session = m_aSessions[ClientId];
	if(LoggedIn(ClientId) && !m_Server.HasLocalRconAuth(ClientId))
		m_Discord.Staff().SetAccount(ClientId, Session.m_DiscordId);
	else
		m_Discord.Staff().ResetClient(ClientId);
}

bool CAccounts::JoinCheckPending(int ClientId) const
{
	return m_aSessions[ClientId].m_JoinDeadline != 0;
}

void CAccounts::BeginJoin(CGameContext &Game, int ClientId)
{
	auto &Session = m_aSessions[ClientId];
	if(LoggedIn(ClientId) || Session.m_JoinName.empty())
	{
		FinishJoin(Game, ClientId);
		return;
	}
	Session.m_JoinDeadline = time_get() + JOIN_TIMEOUT * time_freq();
	Session.m_pJoin = m_Store.LookupAccount(Session.m_JoinName);
}

void CAccounts::CheckJoin(CGameContext &Game, int ClientId, int64_t Now)
{
	auto &Session = m_aSessions[ClientId];
	if(!Session.m_pJoin && Now < Session.m_JoinDeadline)
		Session.m_pJoin = m_Store.LookupAccount(Session.m_JoinName);
	if(Session.m_pJoin && Session.m_pJoin->m_Completed.load())
	{
		const auto &Result = *Session.m_pJoin;
		const auto &Account = Result.m_Account;
		if(Result.m_Success && Account.m_Name == Session.m_JoinName &&
			Account.m_Ip == m_Server.ClientAddrString(ClientId, false) && NameAvailable(ClientId, Account.m_Name.c_str()))
			ApplyAccount(Game, ClientId, Account);
	}
	else if(Now < Session.m_JoinDeadline)
		return;

	FinishJoin(Game, ClientId);
}

void CAccounts::FinishJoin(CGameContext &Game, int ClientId)
{
	auto &Session = m_aSessions[ClientId];
	Session.m_pJoin.reset();
	Session.m_JoinDeadline = 0;
	Game.m_apPlayers[ClientId]->m_IsReady = true;
	CNetMsg_Sv_ReadyToEnter ReadyMsg;
	m_Server.SendPackMsg(&ReadyMsg, MSGFLAG_VITAL | MSGFLAG_FLUSH, ClientId);
	m_Server.ExpireServerInfo();
}

bool CAccounts::CanResume(int ClientId, int IncomingId)
{
	if(!LoggedIn(ClientId))
		return true;

	const auto &Name = m_aSessions[ClientId].m_AccountName;
	CAccount Account;
	return m_aSessions[IncomingId].m_JoinName == Name && m_Store.ReadAccountNow(Name, Account) &&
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
	if(!m_Store.Ready())
		return Tell("Accounts are currently unavailable.");
	if(!m_Discord.GatewayReady())
		return Tell("The server is disconnected from the Discord Gateway. Please try again later.");
	if(!ValidName(pName))
		return Tell("Use 1-15 letters, digits, underscores or hyphens. The Guest_ prefix is reserved.");
	if(Session.m_pWrite)
		return Tell("Your account is being verified.");
	if(Session.m_pRequest || (Session.m_pHistory && Session.m_Code.empty()))
		return Tell("Your name is still being checked.");
	const int64_t Now = time_get();
	if(Now < Session.m_NextRequest)
		return Tell("Please wait before requesting another code.");
	Session.m_NextRequest = Now + 5 * time_freq();

	auto pLookup = m_Store.LookupAccount(pName);
	if(!pLookup)
		return Tell("Accounts are currently unavailable.");
	Cancel(Session);
	Session.m_PendingName = pName;
	Session.m_RegisterRequest = Register;
	Session.m_pRequest = std::move(pLookup);
}

void CAccounts::FinishRequest(CGameContext &Game, int ClientId)
{
	CSession &Session = m_aSessions[ClientId];
	const auto pResult = std::move(Session.m_pRequest);
	const auto &Account = pResult->m_Account;
	const auto Tell = [&](const char *pMessage) {
		Cancel(Session);
		Game.SendChatTarget(ClientId, pMessage);
	};
	if(!pResult->m_Success)
		return Tell("Accounts are currently unavailable.");
	if(Session.m_RegisterRequest && !Account.m_Name.empty())
		return Tell("That name is already registered. Use /login <username>.");
	if(!Session.m_RegisterRequest && Account.m_Name.empty())
		return Tell("That account does not exist.");
	if(!Session.m_RegisterRequest)
		Session.m_PendingName = Account.m_Name;
	// Require Discord verification before reporting whether a ghost account is in use.
	if(!Account.m_Ghost && !NameAvailable(ClientId, Session.m_PendingName.c_str()))
		return Tell("That name is not available.");

	if(!Session.m_RegisterRequest)
		return IssueCode(Game, ClientId, Account.m_DiscordId.c_str());
	if(m_vHistoryQueries.size() >= MAX_HISTORY_QUERIES)
		return Tell("Registration is busy. Please try again shortly.");
	Session.m_pHistory = std::make_shared<CHistoryResult>();
	m_vHistoryQueries.push_back(Session.m_pHistory);
	m_Server.DbPool()->ExecuteWrite(CHistoryResult::Check,
		std::make_unique<CHistoryResult::CRequest>(Session.m_pHistory, Session.m_PendingName.c_str()), "check historical account name");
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
	if(Session.m_pWrite)
		return;
	const auto &Name = Session.m_PendingName;
	if(!NameAvailable(ClientId, Name.c_str()))
	{
		Cancel(Session);
		Game.SendChatTarget(ClientId, "That name is not available.");
		return;
	}
	Session.m_pWrite = m_Store.WriteAccount({Name, DiscordId, m_Server.ClientAddrString(ClientId, false)},
		Session.m_pHistory != nullptr, m_Discord.RegistrationRoleEnabled());
}

void CAccounts::Finish(CGameContext &Game, int ClientId, const CAccountStore::CWriteResult &Result)
{
	CSession &Session = m_aSessions[ClientId];
	// Keep the account data after Cancel clears the result.
	const auto Account = Result.m_Account;
	const auto &Name = Account.m_Name;
	const bool Register = Result.m_Register;
	if(!Result.m_Success || !Result.m_Matched || !NameAvailable(ClientId, Name.c_str()))
	{
		const char *pMessage = "Could not log in. Please request a new code.";
		if(Result.m_Success && !Result.m_Matched && Register)
			pMessage = "That Discord account or name is already registered. Use /login <username>.";
		Cancel(Session);
		Game.SendChatTarget(ClientId, pMessage);
		return;
	}

	if(Register || Result.m_UniqueDiscordLink)
		m_Discord.QueueRegistrationRole(Account.m_DiscordId);
	char aPreviousName[MAX_NAME_LENGTH];
	str_copy(aPreviousName, m_Server.ClientName(ClientId));
	Cancel(Session);
	ApplyAccount(Game, ClientId, Account);
	Game.SendChatTarget(ClientId, Register ? "Account registered. You are logged in." : "You are logged in.");
	if(!Register)
	{
		char aMessage[MAX_CHAT_LENGTH];
		if(Account.m_Ghost)
			str_format(aMessage, sizeof(aMessage), "'%s' has left the game", aPreviousName);
		else
			str_format(aMessage, sizeof(aMessage), "%s is now logged in as %s.", aPreviousName, Name.c_str());
		Game.SendChat(-1, TEAM_ALL, aMessage, -1);
	}
}

void CAccounts::ApplyAccount(CGameContext &Game, int ClientId, const CAccount &Account)
{
	CSession &Session = m_aSessions[ClientId];
	Session.m_AccountName = Account.m_Name;
	Session.m_DiscordId = Account.m_DiscordId;
	ApplyGhost(Game, ClientId, Account.m_Ghost);
	if(!m_Server.HasLocalRconAuth(ClientId))
		m_Discord.Staff().SetAccount(ClientId, Account.m_DiscordId);
	m_Server.SetClientName(ClientId, Account.m_Name.c_str());
	if(!m_Server.ClientIngame(ClientId))
		return;

	if(CCharacter *pCharacter = Game.GetPlayerChar(ClientId))
	{
		pCharacter->m_AccountRankedRun = false;
		pCharacter->m_AccountRankedTeam = false;
		if(pCharacter->m_DDRaceState == ERaceState::STARTED)
			Game.SendChatTarget(ClientId, "Your current run is unranked. Start a new run to record a time.");
	}
	m_Server.ExpireServerInfo();
	Game.SendRename7(ClientId);
	Game.m_apPlayers[ClientId]->m_ScoreQueryResult.reset();
	Game.Score()->PlayerData(ClientId)->Reset();
	m_Server.SetClientScore(ClientId, std::nullopt);
	Game.Score()->LoadPlayerData(ClientId);
}

void CAccounts::Tick(CGameContext &Game)
{
	m_Store.Tick();
	const int64_t Now = time_get();
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		if(JoinCheckPending(ClientId))
			CheckJoin(Game, ClientId, Now);
	}

	if(!Game.DiscordChatEnabled())
		m_DiscordLookups.clear();
	else if(m_Store.Ready())
	{
		CDiscordChatBridge::CIncomingMessage Message;
		for(int i = 0; i < 4 && m_DiscordLookups.size() < 16 && m_Discord.TakeIncoming(Message); ++i)
		{
			if(auto pResult = m_Store.LookupDiscord(Message.m_DiscordId))
				m_DiscordLookups.push_back({std::move(Message), std::move(pResult)});
			else if(Message.m_RconAuthLevel != AUTHED_NO)
				m_Discord.QueueCommandReply(Message, "DDNet could not check your linked account. Try again later.");
		}
	}
	if(!m_Store.Ready())
		return;
	const bool Poll = Now >= m_NextPoll;
	if(Poll)
	{
		m_NextPoll = Now + time_freq() / 2;
		std::erase_if(m_vHistoryQueries, [](const auto &pResult) { return pResult->m_Completed.load(); });
	}

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
	{
		CSession &Session = m_aSessions[ClientId];
		if(!Game.m_apPlayers[ClientId] || !m_Server.ClientIngame(ClientId))
			continue;
		if(Session.m_pRequest && Session.m_pRequest->m_Completed.load())
			FinishRequest(Game, ClientId);
		if(Session.m_pWrite)
		{
			if(Session.m_pWrite->m_Completed.load())
				Finish(Game, ClientId, *Session.m_pWrite);
			continue;
		}
		if(!Poll)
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
	}

	FinishGhostWrites(Game);
	if(!Poll)
		return;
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
