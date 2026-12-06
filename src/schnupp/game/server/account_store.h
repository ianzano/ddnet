#ifndef SCHNUPP_GAME_SERVER_ACCOUNT_STORE_H
#define SCHNUPP_GAME_SERVER_ACCOUNT_STORE_H

#include <engine/server/databases/connection_pool.h>

#include <string>
#include <vector>

class CServer;

class CAccountStore
{
public:
	struct CAccount
	{
		std::string m_Name;
		std::string m_DiscordId;
		std::string m_Ip;
		bool m_Ghost = false;
	};

	struct CWriteResult : ISqlResult
	{
		CAccount m_Account;
		bool m_Register;
		bool m_Matched = false;
		bool m_UniqueDiscordLink = false;
	};

	struct CLookup : ISqlResult
	{
		CAccount m_Account;
		std::string m_Name;
	};

	explicit CAccountStore(CServer &Server);
	void Init();
	void Tick();
	bool Ready() const { return m_Ready; }
	std::shared_ptr<CLookup> LookupAccount(const std::string &Name);
	std::shared_ptr<CLookup> LookupDiscord(const std::string &DiscordId);
	bool ReadAccountNow(const std::string &Name, CAccount &Account);
	std::shared_ptr<CWriteResult> WriteAccount(CAccount Account, bool Register, bool CheckDiscordLink);
	std::shared_ptr<CWriteResult> WriteGhost(const char *pName, bool Enabled);

private:
	struct CInitRequest;
	struct CLookupRequest;
	struct CWriteRequest;
	struct CGhostRequest;

	CServer &m_Server;
	std::string m_LegacyPath;
	std::shared_ptr<ISqlResult> m_pInit;
	std::vector<std::shared_ptr<CLookup>> m_vLookups;
	std::shared_ptr<CLookup> m_pImmediateLookup;
	int64_t m_NextInit = 0;
	bool m_Mysql = false;
	bool m_Ready = false;

	void QueueInit();
	std::shared_ptr<CLookup> Lookup(const std::string &Value, bool ByDiscord);
};

#endif
