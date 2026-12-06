#include "discord_staff.h"

#include <base/log.h>
#include <base/time.h>

#include <engine/server/server.h>
#include <engine/shared/json.h>
#include <engine/shared/jsonwriter.h>

#include <algorithm>
#include <charconv>
#include <vector>

namespace
{
	bool ValidId(const std::string &Value)
	{
		uint64_t Id = 0;
		const auto [pEnd, Error] = std::from_chars(Value.data(), Value.data() + Value.size(), Id);
		return Error == std::errc{} && pEnd == Value.data() + Value.size() &&
		       Id != 0 && Value.front() != '0';
	}

	std::string_view StringField(const json_value *pObject, const char *pKey)
	{
		const auto *pValue = json_object_get(pObject, pKey);
		return pValue->type == json_string ? json_string_get(pValue) : "";
	}

	std::string_view MemberId(const json_value *pMember)
	{
		return StringField(json_object_get(pMember, "user"), "id");
	}
}

void CDiscordStaff::Configure(const std::string &GuildId, const std::string &ModeratorRole, const std::string &AdminRole)
{
	const bool UseModeratorRole = !ModeratorRole.empty() && ModeratorRole != "0";
	const bool UseAdminRole = !AdminRole.empty() && AdminRole != "0";
	if(!UseModeratorRole && !UseAdminRole)
		return;
	if(!ValidId(GuildId))
	{
		log_warn("discord", "schnupp_discord_guild_id must be a numeric Discord server ID when staff roles are configured");
		return;
	}
	if((UseModeratorRole && !ValidId(ModeratorRole)) || (UseAdminRole && !ValidId(AdminRole)) ||
		ModeratorRole == AdminRole || ModeratorRole == GuildId || AdminRole == GuildId)
	{
		log_warn("discord", "schnupp_discord_staff_mod_role_id and schnupp_discord_staff_admin_role_id must use distinct numeric role IDs other than @everyone");
		return;
	}
	m_GuildId = GuildId;
	m_ModeratorRole = UseModeratorRole ? ModeratorRole : "";
	m_AdminRole = UseAdminRole ? AdminRole : "";
}

void CDiscordStaff::SetAccount(int ClientId, const std::string &DiscordId)
{
	if(!Enabled())
		return;
	std::lock_guard Lock(m_Mutex);
	CSession &Session = m_aSessions[ClientId];
	Session = {};
	Session.m_DiscordId = DiscordId;
	Session.m_NeedsLookup = !DiscordId.empty();
}

void CDiscordStaff::ResetClient(int ClientId)
{
	SetAccount(ClientId, "");
}

int CDiscordStaff::RconAuthLevel(const json_value *pMessage) const
{
	if(!Enabled() || StringField(pMessage, "guild_id") != m_GuildId)
		return AUTHED_NO;
	return AuthLevelFromRoles(MemberRoles(json_object_get(pMessage, "member")));
}

std::optional<int> CDiscordStaff::KnownAuthLevel(int ClientId)
{
	if(!Enabled())
		return std::nullopt;
	std::lock_guard Lock(m_Mutex);
	const auto &Session = m_aSessions[ClientId];
	if(!m_Connected || !m_GuildAvailable || Session.m_DiscordId.empty() || Session.m_NeedsLookup)
		return std::nullopt;
	return Level(ClientId);
}

std::string CDiscordStaff::TakeGatewayRequest()
{
	std::lock_guard Lock(m_Mutex);
	const int64_t Now = time_get_impl();
	if(!m_Connected || !m_GuildAvailable || m_NextRequest > Now)
		return {};

	const std::string Nonce = std::to_string(m_LastNonce + 1);
	std::vector<const char *> vpUserIds;
	for(CSession &Session : m_aSessions)
	{
		if(!Session.m_NeedsLookup || Session.m_RequestDeadline > Now)
			continue;

		const bool AlreadyQueued = std::ranges::any_of(vpUserIds, [&](const char *pId) {
			return Session.m_DiscordId == pId;
		});
		if(!AlreadyQueued)
		{
			if(vpUserIds.size() == 100)
				continue;
			vpUserIds.push_back(Session.m_DiscordId.c_str());
		}
		Session.m_RequestNonce = Nonce;
		Session.m_RequestDeadline = Now + 15 * time_freq();
	}
	if(vpUserIds.empty())
		return {};

	++m_LastNonce;
	m_NextRequest = Now + time_freq();
	CJsonStringWriter Json;
	Json.BeginObject();
	Json.WriteAttribute("op");
	Json.WriteIntValue(8);
	Json.WriteAttribute("d");
	Json.BeginObject();
	Json.WriteAttribute("guild_id");
	Json.WriteStrValue(m_GuildId.c_str());
	Json.WriteAttribute("user_ids");
	Json.BeginArray();
	for(const char *pId : vpUserIds)
		Json.WriteStrValue(pId);
	Json.EndArray();
	Json.WriteAttribute("nonce");
	Json.WriteStrValue(Nonce.c_str());
	Json.EndObject();
	Json.EndObject();
	return Json.GetOutputString();
}

int CDiscordStaff::MemberRoles(const json_value *pMember) const
{
	int Roles = 0;
	const auto *pRoles = json_object_get(pMember, "roles");
	for(int i = 0; i < json_array_length(pRoles); ++i)
	{
		const auto *pRole = json_array_get(pRoles, i);
		if(pRole->type != json_string)
			continue;
		const std::string_view Role = json_string_get(pRole);
		if(!m_ModeratorRole.empty() && Role == m_ModeratorRole)
			Roles |= ROLE_MODERATOR;
		if(!m_AdminRole.empty() && Role == m_AdminRole)
			Roles |= ROLE_ADMIN;
	}
	return Roles;
}

void CDiscordStaff::InvalidateRoles()
{
	for(CSession &Session : m_aSessions)
	{
		Session.m_Roles = 0;
		Session.m_RequestNonce.clear();
		Session.m_RequestDeadline = 0;
		Session.m_NeedsLookup = !Session.m_DiscordId.empty();
	}
}

void CDiscordStaff::OnGatewayEvent(std::string_view Event, const json_value *pData)
{
	std::lock_guard Lock(m_Mutex);
	if(Event == "DISCONNECTED")
	{
		m_Connected = false;
		InvalidateRoles();
		return;
	}
	if(Event == "READY" || Event == "RESUMED")
	{
		m_Connected = true;
		if(Event == "READY")
			m_GuildAvailable = false;
		return;
	}
	if(Event == "GUILD_CREATE" || Event == "GUILD_DELETE")
	{
		if(StringField(pData, "id") == m_GuildId)
		{
			const auto *pUnavailable = json_object_get(pData, "unavailable");
			m_GuildAvailable = Event == "GUILD_CREATE" &&
					   !(pUnavailable->type == json_boolean && json_boolean_get(pUnavailable));
			if(!m_GuildAvailable)
				InvalidateRoles();
		}
		return;
	}
	if(!m_Connected || !m_GuildAvailable || StringField(pData, "guild_id") != m_GuildId)
		return;

	if(Event == "GUILD_MEMBERS_CHUNK")
	{
		// Targeted requests ask for at most 100 IDs, which fit in one chunk.
		const auto *pCount = json_object_get(pData, "chunk_count");
		const auto Nonce = StringField(pData, "nonce");
		if(Nonce.empty() || pCount->type != json_integer || json_int_get(pCount) != 1)
			return;
		const auto *pMembers = json_object_get(pData, "members");
		const int64_t Now = time_get_impl();
		for(CSession &Session : m_aSessions)
		{
			if(Session.m_RequestNonce != Nonce || Session.m_RequestDeadline <= Now)
				continue;
			Session.m_NeedsLookup = false;
			Session.m_RequestNonce.clear();
			Session.m_Roles = 0;
			for(int i = 0; i < json_array_length(pMembers); ++i)
			{
				const auto *pMember = json_array_get(pMembers, i);
				if(MemberId(pMember) == Session.m_DiscordId)
				{
					Session.m_Roles = MemberRoles(pMember);
					break;
				}
			}
		}
		return;
	}

	if(Event == "GUILD_ROLE_DELETE")
	{
		const auto Role = StringField(pData, "role_id");
		const int DeletedRole = !m_AdminRole.empty() && Role == m_AdminRole ? ROLE_ADMIN :
					!m_ModeratorRole.empty() && Role == m_ModeratorRole ? ROLE_MODERATOR : 0;
		if(DeletedRole)
		{
			for(CSession &Session : m_aSessions)
			{
				Session.m_Roles &= ~DeletedRole;
				Session.m_RequestNonce.clear();
				Session.m_RequestDeadline = 0;
			}
		}
		return;
	}

	if(Event == "GUILD_MEMBER_ADD" || Event == "GUILD_MEMBER_UPDATE" || Event == "GUILD_MEMBER_REMOVE")
	{
		const auto UserId = MemberId(pData);
		if(UserId.empty())
			return;
		const int Roles = Event == "GUILD_MEMBER_REMOVE" ? 0 : MemberRoles(pData);
		for(CSession &Session : m_aSessions)
		{
			if(Session.m_DiscordId == UserId)
			{
				Session.m_Roles = Roles;
				Session.m_NeedsLookup = false;
				// A member event takes precedence over an outstanding lookup.
				Session.m_RequestNonce.clear();
			}
		}
	}
}

int CDiscordStaff::AuthLevelFromRoles(int Roles)
{
	return Roles & ROLE_ADMIN ? AUTHED_ADMIN : Roles & ROLE_MODERATOR ? AUTHED_MOD : AUTHED_NO;
}

int CDiscordStaff::Level(int ClientId) const
{
	return AuthLevelFromRoles(m_aSessions[ClientId].m_Roles);
}

void CDiscordStaff::Sync(CServer &Server)
{
	if(!Enabled())
		return;
	std::array<int, MAX_CLIENTS> aLevels;
	{
		std::lock_guard Lock(m_Mutex);
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
			aLevels[ClientId] = Level(ClientId);
	}
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ++ClientId)
		Server.SetDiscordRconAuth(ClientId, aLevels[ClientId]);
}

void CDiscordStaff::SyncClient(CServer &Server, int ClientId)
{
	if(!Enabled())
		return;
	int AuthLevel;
	{
		std::lock_guard Lock(m_Mutex);
		AuthLevel = Level(ClientId);
	}
	Server.SetDiscordRconAuth(ClientId, AuthLevel);
}
