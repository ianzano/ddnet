#include <base/log.h>
#include <base/logger.h>
#include <base/str.h>

#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/shared/packer.h>
#include <engine/shared/protocol.h>

#include <generated/protocol7.h>

#include <schnupp/game/server/discord_chat_bridge.h>

#include <utility>

namespace
{
	class CDiscordRconLogger : public ILogger
	{
	public:
		std::string m_Output;
		bool m_Truncated = false;

		void Log(const CLogMessage *pMessage) override
		{
			if(m_Filter.Filters(pMessage) || m_Truncated)
				return;

			char aWithIps[sizeof(pMessage->m_aLine)];
			char aWithoutIps[sizeof(pMessage->m_aLine)];
			CServer::StrHideIps(pMessage->Message(), aWithIps, sizeof(aWithIps), aWithoutIps, sizeof(aWithoutIps));
			if(!str_utf8_check(aWithoutIps))
				return;
			if(m_Output.size() + str_length(aWithoutIps) + 1 > 16 * 1024)
			{
				m_Truncated = true;
				return;
			}
			m_Output += aWithoutIps;
			m_Output += '\n';
		}
	};
}

bool CServer::HasLocalRconAuth(int ClientId) const
{
	return m_aClients[ClientId].m_AuthKey >= 0;
}

bool CServer::IsGhost(int ClientId) const
{
	return ClientId >= 0 && ClientId < MAX_CLIENTS && m_aClients[ClientId].m_Ghost;
}

bool CServer::CanSeePlayer(int Viewer, int Target) const
{
	if(Viewer == Target || !IsGhost(Target))
		return true;
	if(Viewer >= 0 && !ClientIngame(Viewer))
		return false;
	const int ViewerAuth = GetAuthedState(Viewer);
	if(ViewerAuth == AUTHED_ADMIN)
		return true;
	return ViewerAuth == AUTHED_MOD && GetAuthedState(Target) < AUTHED_ADMIN &&
	       (HasLocalRconAuth(Target) || m_pDiscordChatBridge->Staff().KnownAuthLevel(Target).value_or(AUTHED_ADMIN) < AUTHED_ADMIN);
}

void CServer::SetGhost(int ClientId, bool Enabled)
{
	if(m_aClients[ClientId].m_Ghost == Enabled)
		return;
	m_aClients[ClientId].m_Ghost = Enabled;
	ExpireServerInfo();
}

std::string CServer::ExecuteDiscordRcon(int AuthLevel, const char *pDiscordId, const char *pCommand)
{
	if(AuthLevel != AUTHED_ADMIN && AuthLevel != AUTHED_MOD)
		return "You do not have a DDNet RCON role.";

	log_info("discord", "Dispatching RCON command for Discord user %s (role %s)", pDiscordId, CAuthManager::AuthLevelToRoleName(AuthLevel));
	const int PreviousClientId = std::exchange(m_RconClientId, IServer::RCON_CID_SERV);
	const int PreviousLevel = std::exchange(m_RconAuthLevel, AuthLevel);
	m_DiscordRconActive = true;
	CDiscordRconLogger Logger;
	{
		CLogScope Scope(&Logger);
		Console()->ExecuteLineFlag(pCommand, CFGFLAG_SERVER, IConsole::CLIENT_ID_UNSPECIFIED);
	}
	m_DiscordRconActive = false;
	m_RconAuthLevel = PreviousLevel;
	m_RconClientId = PreviousClientId;

	if(Logger.m_Truncated)
		Logger.m_Output += "[Output truncated]\n";
	if(Logger.m_Output.empty())
		return "Command completed without console output.";
	return std::move(Logger.m_Output);
}

void CServer::SetDiscordRconAuth(int ClientId, int Level)
{
	CClient &Client = m_aClients[ClientId];
	if(Client.m_State == CClient::STATE_EMPTY || Client.m_DiscordAuthLevel == Level || HasLocalRconAuth(ClientId))
		return;
	if(Level != AUTHED_NO && Client.m_DiscordAuthLevel == AUTHED_NO && !ClientIngame(ClientId))
		return;

	if(Client.m_DiscordAuthLevel != AUTHED_NO)
		LogoutClient(ClientId, "Discord");

	if(Level != AUTHED_NO)
	{
		Client.m_DiscordAuthLevel = Level;
		FinishRconAuth(ClientId, true);
	}
}

void CServer::FinishRconAuth(int ClientId, bool SendRconCmds)
{
	if(!IsSixup(ClientId))
	{
		CMsgPacker Msg(NETMSG_RCON_AUTH_STATUS, true);
		Msg.AddInt(1); // authed
		Msg.AddInt(1); // cmdlist
		SendMsg(&Msg, MSGFLAG_VITAL, ClientId);
	}
	else
	{
		CMsgPacker Msg(protocol7::NETMSG_RCON_AUTH_ON, true, true);
		SendMsg(&Msg, MSGFLAG_VITAL, ClientId);
	}

	if(SendRconCmds)
	{
		m_aClients[ClientId].m_pRconCmdToSend = Console()->FirstCommandInfo(ClientId, CFGFLAG_SERVER);
		SendRconCmdGroupStart(ClientId);
		if(m_aClients[ClientId].m_pRconCmdToSend == nullptr)
			SendRconCmdGroupEnd(ClientId);
	}

	CRconRole *pRole = m_AuthManager.FindRole(CAuthManager::AuthLevelToRoleName(GetAuthedState(ClientId)));
	dbg_assert(pRole != nullptr, "pRole is nullptr");
	char aMessage[512];
	str_format(aMessage, sizeof(aMessage), "Successfully authenticated as %s. %s remote console access granted.",
		pRole->Name(), pRole->IsAdmin() ? "Full" : "Limited");
	SendRconLine(ClientId, aMessage);
	log_info("server", "ClientId=%d authed with key='%s' (%s)", ClientId, GetAuthName(ClientId), pRole->Name());

	if(!ClientSupportsServerMaxClients(ClientId))
		SendRconLine(ClientId, "Your client does not see the real client IDs of this server. Use a more recent DDNet client.");

	GameServer()->OnSetAuthed(ClientId, pRole);
}
