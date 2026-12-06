#include <base/log.h>
#include <base/str.h>

#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/shared/packer.h>
#include <engine/shared/protocol.h>

#include <generated/protocol7.h>

bool CServer::HasLocalRconAuth(int ClientId) const
{
	return m_aClients[ClientId].m_AuthKey >= 0;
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
