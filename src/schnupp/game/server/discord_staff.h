#ifndef SCHNUPP_GAME_SERVER_DISCORD_STAFF_H
#define SCHNUPP_GAME_SERVER_DISCORD_STAFF_H

#include <engine/shared/protocol.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

class CServer;
struct _json_value;

class CDiscordStaff
{
public:
	void Configure(const std::string &GuildId, const std::string &ModeratorRole, const std::string &AdminRole);
	bool Enabled() const { return !m_GuildId.empty(); }
	int RconAuthLevel(const _json_value *pMessage) const;
	std::optional<int> KnownAuthLevel(int ClientId);
	void SetAccount(int ClientId, const std::string &DiscordId);
	void ResetClient(int ClientId);
	void Sync(CServer &Server);
	void SyncClient(CServer &Server, int ClientId);

	std::string TakeGatewayRequest();
	void OnGatewayEvent(std::string_view Event, const _json_value *pData);

private:
	enum
	{
		ROLE_MODERATOR = 1,
		ROLE_ADMIN = 2,
	};
	struct CSession
	{
		std::string m_DiscordId;
		std::string m_RequestNonce;
		int64_t m_RequestDeadline = 0;
		bool m_NeedsLookup = false;
		int m_Roles = 0;
	};

	std::string m_GuildId;
	std::string m_ModeratorRole;
	std::string m_AdminRole;
	std::mutex m_Mutex;
	bool m_Connected = false;
	bool m_GuildAvailable = false;
	uint64_t m_LastNonce = 0;
	int64_t m_NextRequest = 0;
	std::array<CSession, MAX_CLIENTS> m_aSessions;

	int MemberRoles(const _json_value *pMember) const;
	static int AuthLevelFromRoles(int Roles);
	void InvalidateRoles();
	int Level(int ClientId) const;
};

#endif
