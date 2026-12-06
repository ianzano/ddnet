#include "account_store.h"

#include <base/fs.h>
#include <base/hash.h>
#include <base/log.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/server/databases/connection.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <sqlite3.h>

#include <chrono>
#include <initializer_list>
#include <thread>
#include <utility>
#include <vector>

namespace
{
	using CAccount = CAccountStore::CAccount;

	std::string NameKey(std::string Name)
	{
		for(char &Ch : Name)
			if(Ch >= 'A' && Ch <= 'Z')
				Ch += 'a' - 'A';
		return Name;
	}

	class CAccountQueries
	{
		IDbConnection &m_Db;
		char *m_pError;
		int m_ErrorSize;

	public:
		const std::string m_Table;

		CAccountQueries(IDbConnection &Db, char *pError, int ErrorSize) :
			m_Db(Db), m_pError(pError), m_ErrorSize(ErrorSize), m_Table(std::string(Db.GetPrefix()) + "_schnupp_accounts")
		{
		}

		bool Prepare(const std::string &Sql, std::initializer_list<const char *> Values)
		{
			if(!m_Db.PrepareStatement(Sql.c_str(), m_pError, m_ErrorSize))
				return false;
			int Index = 1;
			for(const char *pValue : Values)
			{
				if(pValue)
					m_Db.BindString(Index, pValue);
				else
					m_Db.BindNull(Index);
				++Index;
			}
			return true;
		}

		bool Step(bool &End) { return m_Db.Step(&End, m_pError, m_ErrorSize); }

		bool Update(const std::string &Sql, std::initializer_list<const char *> Values, int &Updated)
		{
			return Prepare(Sql, Values) && m_Db.ExecuteUpdate(&Updated, m_pError, m_ErrorSize);
		}

		bool Execute(const std::string &Sql)
		{
			int Updated;
			return Update(Sql, {}, Updated);
		}

		bool Read(const char *pName, CAccount &Account)
		{
			const auto Key = NameKey(pName);
			bool End;
			if(!Prepare("SELECT a.name, a.discord_id, a.ip, EXISTS(SELECT 1 FROM " + m_Table + "_ghost g WHERE g.name_key=a.name_key) FROM " +
					   m_Table + " a WHERE a.name_key=?", {Key.c_str()}) ||
				!Step(End))
				return false;
			if(!End)
			{
				char aName[MAX_NAME_LENGTH];
				char aDiscordId[33];
				char aIp[65];
				m_Db.GetString(1, aName, sizeof(aName));
				m_Db.GetString(2, aDiscordId, sizeof(aDiscordId));
				m_Db.GetString(3, aIp, sizeof(aIp));
				Account = {aName, aDiscordId, aIp, m_Db.GetInt(4) != 0};
			}
			return true;
		}

		bool ReadDiscord(const char *pId, std::string &Name, bool *pGhost = nullptr)
		{
			bool End;
			if(!Prepare("SELECT a.name, EXISTS(SELECT 1 FROM " + m_Table + "_ghost g WHERE g.name_key=a.name_key) FROM " +
					   m_Table + " a WHERE a.discord_id=? LIMIT 2", {pId}) ||
				!Step(End))
				return false;
			if(!End)
			{
				char aName[MAX_NAME_LENGTH];
				m_Db.GetString(1, aName, sizeof(aName));
				if(pGhost)
					*pGhost = m_Db.GetInt(2) != 0;
				if(!Step(End))
					return false;
				if(End)
					Name = aName;
			}
			return true;
		}

		bool HasDiscord(const char *pId, const char *pColumn, bool &Found)
		{
			bool End;
			if(!Prepare("SELECT 1 FROM " + m_Table + " WHERE " + pColumn + "=? LIMIT 1", {pId}) || !Step(End))
				return false;
			Found = !End;
			return true;
		}

		bool Insert(const CAccount &Account, const char *pClaim, bool IgnoreConflict, int &Updated)
		{
			const auto Key = NameKey(Account.m_Name);
			const char *pInsert = IgnoreConflict ? m_Db.InsertIgnore() : "INSERT";
			return Update(std::string(pInsert) + " INTO " + m_Table + " (name_key, name, discord_id, ip, discord_key) VALUES (?, ?, ?, ?, ?)",
				{Key.c_str(), Account.m_Name.c_str(), Account.m_DiscordId.c_str(), Account.m_Ip.c_str(), pClaim}, Updated);
		}
	};

	bool ReadLegacyAccounts(const char *pPath, std::vector<CAccount> &vAccounts, char *pError, int ErrorSize)
	{
		sqlite3 *pRawDb = nullptr;
		const int OpenResult = sqlite3_open_v2(pPath, &pRawDb, SQLITE_OPEN_READONLY, nullptr);
		const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> pDb(pRawDb, sqlite3_close);
		sqlite3_stmt *pRawQuery = nullptr;
		const int PrepareResult = OpenResult == SQLITE_OK ?
						  sqlite3_prepare_v2(pDb.get(), "SELECT name, discord_id, ip FROM accounts ORDER BY name COLLATE BINARY", -1, &pRawQuery, nullptr) :
						  OpenResult;
		const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> pQuery(pRawQuery, sqlite3_finalize);
		int Result = PrepareResult;
		if(Result == SQLITE_OK)
		{
			while((Result = sqlite3_step(pQuery.get())) == SQLITE_ROW)
			{
				const auto *pName = reinterpret_cast<const char *>(sqlite3_column_text(pQuery.get(), 0));
				const auto *pId = reinterpret_cast<const char *>(sqlite3_column_text(pQuery.get(), 1));
				const auto *pIp = reinterpret_cast<const char *>(sqlite3_column_text(pQuery.get(), 2));
				if(!pName || !pId || !pIp || !pName[0] || !pId[0] ||
					str_length(pName) >= MAX_NAME_LENGTH || str_length(pId) > 32 || str_length(pIp) > 64 ||
					str_length(pName) != sqlite3_column_bytes(pQuery.get(), 0) ||
					str_length(pId) != sqlite3_column_bytes(pQuery.get(), 1) ||
					str_length(pIp) != sqlite3_column_bytes(pQuery.get(), 2))
				{
					str_copy(pError, "Invalid row in the legacy account database", ErrorSize);
					return false;
				}
				vAccounts.push_back({pName, pId, pIp});
			}
		}
		if(Result == SQLITE_DONE)
			return true;
		str_format(pError, ErrorSize, "Could not read the legacy account database: %s", sqlite3_errmsg(pDb.get()));
		return false;
	}

	bool ImportLegacy(CAccountQueries &Queries, const std::string &Migrations, const std::vector<CAccount> &vAccounts, bool &Imported, char *pError, int ErrorSize)
	{
		std::string Snapshot;
		for(const auto &Account : vAccounts)
		{
			Snapshot.append(Account.m_Name).push_back('\0');
			Snapshot.append(Account.m_DiscordId).push_back('\0');
			Snapshot.append(Account.m_Ip).push_back('\0');
		}
		char aDigest[SHA256_MAXSTRSIZE];
		sha256_str(sha256(Snapshot.data(), Snapshot.size()), aDigest, sizeof(aDigest));
		bool End;
		if(!Queries.Prepare("SELECT source FROM " + Migrations + " WHERE source=?", {aDigest}) || !Queries.Step(End))
			return false;
		if(!End)
			return true;

		int Updated;
		if(!Queries.Update("INSERT INTO " + Migrations + " (source) VALUES (?)", {aDigest}, Updated))
			return false;
		for(const auto &Account : vAccounts)
		{
			CAccount Existing;
			if(!Queries.Read(Account.m_Name.c_str(), Existing))
				return false;
			if(!Existing.m_Name.empty())
			{
				if(Existing.m_Name != Account.m_Name || Existing.m_DiscordId != Account.m_DiscordId)
				{
					str_copy(pError, "Conflicting account name during legacy import", ErrorSize);
					return false;
				}
				// A login since the last import may already have updated the IP.
				continue;
			}
			bool Claimed;
			if(!Queries.HasDiscord(Account.m_DiscordId.c_str(), "discord_key", Claimed) ||
				!Queries.Insert(Account, Claimed ? nullptr : Account.m_DiscordId.c_str(), false, Updated))
				return false;
		}
		Imported = true;
		return true;
	}
}

struct CAccountStore::CInitRequest : ISqlData
{
	CInitRequest(std::shared_ptr<ISqlResult> pResult, std::string LegacyPath, bool Mysql) :
		ISqlData(std::move(pResult)), m_LegacyPath(std::move(LegacyPath)), m_Mysql(Mysql)
	{
	}
	std::string m_LegacyPath;
	bool m_Mysql;

	static bool Run(IDbConnection *pDb, const ISqlData *pData, char *pError, int ErrorSize)
	{
		const auto &Request = *static_cast<const CInitRequest *>(pData);
		CAccountQueries Queries(*pDb, pError, ErrorSize);
		const char *pOptions = Request.m_Mysql ? " ENGINE=InnoDB DEFAULT CHARACTER SET ascii COLLATE ascii_bin" : "";
		if(!Queries.Execute("CREATE TABLE IF NOT EXISTS " + Queries.m_Table +
				   " (name_key VARCHAR(15) PRIMARY KEY NOT NULL, name VARCHAR(15) NOT NULL,"
				   " discord_id VARCHAR(32) NOT NULL, ip VARCHAR(64) NOT NULL, discord_key VARCHAR(32) UNIQUE" +
				   (Request.m_Mysql ? ", INDEX (discord_id))" : ")") +
				   pOptions))
			return false;
		if(!Request.m_Mysql && !Queries.Execute("CREATE INDEX IF NOT EXISTS " + Queries.m_Table + "_discord_id ON " + Queries.m_Table + " (discord_id)"))
			return false;
		if(!Queries.Execute("CREATE TABLE IF NOT EXISTS " + Queries.m_Table + "_ghost (name_key VARCHAR(15) PRIMARY KEY NOT NULL)" + pOptions))
			return false;
		if(!fs_is_file(Request.m_LegacyPath.c_str()))
			return true;

		std::vector<CAccount> vAccounts;
		if(!ReadLegacyAccounts(Request.m_LegacyPath.c_str(), vAccounts, pError, ErrorSize))
			return false;
		if(vAccounts.empty())
			return true;
		const std::string Migrations = Queries.m_Table + "_migrations";
		if(!Queries.Execute("CREATE TABLE IF NOT EXISTS " + Migrations + " (source VARCHAR(64) PRIMARY KEY NOT NULL)" + pOptions) ||
			!pDb->BeginTransaction(pError, ErrorSize))
			return false;
		bool Imported = false;
		if(ImportLegacy(Queries, Migrations, vAccounts, Imported, pError, ErrorSize) && pDb->EndTransaction(true, pError, ErrorSize))
		{
			if(Imported)
				log_info("accounts", "Imported legacy account snapshot (%zu rows)", vAccounts.size());
			return true;
		}
		char aRollbackError[256];
		if(!pDb->EndTransaction(false, aRollbackError, sizeof(aRollbackError)))
			log_error("accounts", "Could not roll back account migration: %s", aRollbackError);
		return false;
	}
};

struct CAccountStore::CLookupRequest : ISqlData
{
	CLookupRequest(const std::shared_ptr<CLookup> &pResult, std::string Value, bool ByDiscord) :
		ISqlData(pResult), m_Value(std::move(Value)), m_ByDiscord(ByDiscord)
	{
	}
	std::string m_Value;
	bool m_ByDiscord;

	static bool Run(IDbConnection *pDb, const ISqlData *pData, char *pError, int ErrorSize)
	{
		const auto &Request = *static_cast<const CLookupRequest *>(pData);
		auto &Result = *static_cast<CLookup *>(pData->m_pResult.get());
		CAccountQueries Queries(*pDb, pError, ErrorSize);
		if(Request.m_ByDiscord)
			return Queries.ReadDiscord(Request.m_Value.c_str(), Result.m_Name, &Result.m_Account.m_Ghost);
		return Queries.Read(Request.m_Value.c_str(), Result.m_Account);
	}
};

struct CAccountStore::CWriteRequest : ISqlData
{
	CWriteRequest(const std::shared_ptr<CWriteResult> &pResult, bool CheckDiscordLink) :
		ISqlData(pResult), m_CheckDiscordLink(CheckDiscordLink)
	{
	}
	bool m_CheckDiscordLink;

	static bool Run(IDbConnection *pDb, const ISqlData *pData, char *pError, int ErrorSize)
	{
		const auto &Request = *static_cast<const CWriteRequest *>(pData);
		auto &Result = *static_cast<CWriteResult *>(pData->m_pResult.get());
		auto &Account = Result.m_Account;
		CAccountQueries Queries(*pDb, pError, ErrorSize);
		int Updated;
		if(Result.m_Register)
		{
			bool Found;
			if(!Queries.HasDiscord(Account.m_DiscordId.c_str(), "discord_id", Found))
				return false;
			if(Found)
				return true;
			if(!Queries.Insert(Account, Account.m_DiscordId.c_str(), true, Updated))
				return false;
			Result.m_Matched = Updated == 1;
			return true;
		}

		const auto Key = NameKey(Account.m_Name);
		if(!Queries.Update("UPDATE " + Queries.m_Table + " SET ip=? WHERE name_key=? AND name=? AND discord_id=?",
			   {Account.m_Ip.c_str(), Key.c_str(), Account.m_Name.c_str(), Account.m_DiscordId.c_str()}, Updated))
			return false;
		// Read back the flag even if MySQL reports no change to the address.
		CAccount Current;
		if(!Queries.Read(Account.m_Name.c_str(), Current))
			return false;
		Result.m_Matched = Current.m_Name == Account.m_Name && Current.m_DiscordId == Account.m_DiscordId && Current.m_Ip == Account.m_Ip;
		Account.m_Ghost = Current.m_Ghost;
		if(Result.m_Matched && Request.m_CheckDiscordLink)
		{
			std::string Name;
			Result.m_UniqueDiscordLink = Queries.ReadDiscord(Account.m_DiscordId.c_str(), Name) && !Name.empty();
		}
		return true;
	}
};

struct CAccountStore::CGhostRequest : ISqlData
{
	explicit CGhostRequest(const std::shared_ptr<CWriteResult> &pResult) :
		ISqlData(pResult)
	{
	}

	static bool Run(IDbConnection *pDb, const ISqlData *pData, char *pError, int ErrorSize)
	{
		auto &Result = static_cast<CWriteResult &>(*pData->m_pResult);
		CAccountQueries Queries(*pDb, pError, ErrorSize);
		const bool Enabled = Result.m_Account.m_Ghost;
		CAccount Account;
		if(!Queries.Read(Result.m_Account.m_Name.c_str(), Account))
			return false;
		if(Account.m_Name.empty())
			return true;

		const std::string Key = NameKey(Account.m_Name);
		int Updated;
		const std::string Table = Queries.m_Table + "_ghost";
		const std::string Sql = Enabled ? std::string(pDb->InsertIgnore()) + " INTO " + Table + " (name_key) VALUES (?)" :
						  "DELETE FROM " + Table + " WHERE name_key=?";
		if(!Queries.Update(Sql, {Key.c_str()}, Updated))
			return false;
		Result.m_Matched = true;
		Account.m_Ghost = Enabled;
		Result.m_Account = std::move(Account);
		return true;
	}
};

std::shared_ptr<CAccountStore::CWriteResult> CAccountStore::WriteGhost(const char *pName, bool Enabled)
{
	auto pResult = std::make_shared<CWriteResult>();
	pResult->m_Account.m_Name = pName;
	pResult->m_Account.m_Ghost = Enabled;
	m_Server.DbPool()->ExecutePrimary(CGhostRequest::Run, std::make_unique<CGhostRequest>(pResult), "set ghost");
	return pResult;
}

CAccountStore::CAccountStore(CServer &Server) :
	m_Server(Server)
{
}

void CAccountStore::Init()
{
	char aPath[IO_MAX_PATH_LENGTH];
	m_Server.Storage()->GetCompletePath(IStorage::TYPE_SAVE, "schnupp-accounts.sqlite", aPath, sizeof(aPath));
	m_LegacyPath = aPath;
	m_Mysql = m_Server.Config()->m_SvUseSql;
	QueueInit();
}

void CAccountStore::QueueInit()
{
	m_pInit = std::make_shared<ISqlResult>();
	m_Server.DbPool()->ExecutePrimary(CInitRequest::Run,
		std::make_unique<CInitRequest>(m_pInit, m_LegacyPath, m_Mysql), "initialize accounts");
	m_NextInit = time_get() + 5 * time_freq();
}

void CAccountStore::Tick()
{
	if(m_Ready || !m_pInit || !m_pInit->m_Completed.load())
		return;
	if(m_pInit->m_Success)
	{
		m_Ready = true;
		m_pInit.reset();
		log_info("accounts", "Accounts ready on the primary DDNet database (%s)", m_Mysql ? "MySQL" : "SQLite");
	}
	else if(time_get() >= m_NextInit)
		QueueInit();
}

std::shared_ptr<CAccountStore::CLookup> CAccountStore::Lookup(const std::string &Value, bool ByDiscord)
{
	std::erase_if(m_vLookups, [](const auto &pResult) { return pResult->m_Completed.load(); });
	if(!m_Ready || m_vLookups.size() >= 32)
		return nullptr;
	auto pResult = std::make_shared<CLookup>();
	m_vLookups.push_back(pResult);
	m_Server.DbPool()->ExecutePrimary(CLookupRequest::Run, std::make_unique<CLookupRequest>(pResult, Value, ByDiscord), "look up account");
	return pResult;
}

std::shared_ptr<CAccountStore::CLookup> CAccountStore::LookupAccount(const std::string &Name)
{
	return Lookup(Name, false);
}

std::shared_ptr<CAccountStore::CLookup> CAccountStore::LookupDiscord(const std::string &DiscordId)
{
	return Lookup(DiscordId, true);
}

bool CAccountStore::ReadAccountNow(const std::string &Name, CAccount &Account)
{
	if(m_pImmediateLookup && !m_pImmediateLookup->m_Completed.load())
		return false;
	m_pImmediateLookup = LookupAccount(Name);
	if(!m_pImmediateLookup)
		return false;
	// Connection resumption is synchronous. Limit how long it can hold up the game.
	using namespace std::chrono_literals;
	const auto Deadline = std::chrono::steady_clock::now() + 20ms;
	while(!m_pImmediateLookup->m_Completed.load() && std::chrono::steady_clock::now() < Deadline)
		std::this_thread::sleep_for(1ms);
	if(!m_pImmediateLookup->m_Completed.load() || !m_pImmediateLookup->m_Success)
		return false;
	Account = std::move(m_pImmediateLookup->m_Account);
	return true;
}

std::shared_ptr<CAccountStore::CWriteResult> CAccountStore::WriteAccount(CAccount Account, bool Register, bool CheckDiscordLink)
{
	auto pResult = std::make_shared<CWriteResult>();
	pResult->m_Account = std::move(Account);
	pResult->m_Register = Register;
	m_Server.DbPool()->ExecutePrimary(CWriteRequest::Run, std::make_unique<CWriteRequest>(pResult, CheckDiscordLink),
		Register ? "register account" : "update account login");
	return pResult;
}
