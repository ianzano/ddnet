#include "test.h"

#include <base/logger.h>
#include <base/types.h>

#include <engine/engine.h>
#include <engine/http.h>
#include <engine/kernel.h>
#include <engine/server/databases/connection.h>
#include <engine/server/databases/connection_pool.h>
#include <engine/server/register.h>
#include <engine/server/server.h>
#include <engine/server/server_logger.h>
#include <engine/shared/assertion_logger.h>
#include <engine/shared/config.h>

#include <generated/protocol.h>

#include <game/server/entities/character.h>
#include <game/server/entities/laser.h>
#include <game/server/gamecontext.h>
#include <game/server/gamecontroller.h>
#include <game/server/gameworld.h>
#include <game/server/player.h>
//<schnupp>
#include <game/server/teams.h>
//</schnupp>
#include <game/version.h>

//<schnupp>
#include <schnupp/game/server/account_store.h>
//</schnupp>

#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <thread>

bool IsInterrupted()
{
	return false;
}

#if defined(CONF_PLATFORM_ANDROID)
std::vector<std::string> FetchAndroidServerCommandQueue()
{
	return {};
}
#endif

class GameWorld : public ::testing::Test // NOLINT(readability-identifier-naming)
{
public:
	IGameServer *m_pGameServer = nullptr;
	CServer *m_pServer = nullptr;
	std::unique_ptr<IKernel> m_pKernel;
	CTestInfo m_TestInfo;
	std::unique_ptr<IStorage> m_pStorage;
	CConfig m_ConfigBackup;

	CGameContext *GameServer() // NOLINT(readability-make-member-function-const)
	{
		return (CGameContext *)m_pGameServer;
	}

	GameWorld()
	{
		m_ConfigBackup = g_Config;

		CServer *pServer = CreateServer();
		m_pServer = pServer;

		m_pKernel = std::unique_ptr<IKernel>(IKernel::Create());
		m_pKernel->RegisterInterface(m_pServer);

		IEngine *pEngine = CreateTestEngine(GAME_NAME);
		m_pKernel->RegisterInterface(pEngine);

		m_TestInfo.m_DeleteTestStorageFilesOnSuccess = true;
		m_pStorage = m_TestInfo.CreateTestStorage();
		EXPECT_NE(m_pStorage, nullptr);
		m_pKernel->RegisterInterface(m_pStorage.get(), false);

		IConsole *pConsole = CreateConsole(CFGFLAG_SERVER | CFGFLAG_ECON).release();
		m_pKernel->RegisterInterface(pConsole);

		IConfigManager *pConfigManager = CreateConfigManager();
		m_pKernel->RegisterInterface(pConfigManager);

		IEngineHttp *pEngineHttp = CreateEngineHttp();
		m_pKernel->RegisterInterface(pEngineHttp); // IEngineHttp
		m_pKernel->RegisterInterface(static_cast<IHttp *>(pEngineHttp), false);

		IEngineAntibot *pEngineAntibot = CreateEngineAntibot();
		m_pKernel->RegisterInterface(pEngineAntibot);
		m_pKernel->RegisterInterface(static_cast<IAntibot *>(pEngineAntibot), false);

		m_pGameServer = CreateGameServer();
		m_pKernel->RegisterInterface(m_pGameServer);

		pEngine->Init();
		pConsole->Init();
		pConfigManager->Init();

		m_pServer->RegisterCommands();

		EXPECT_NE(m_pServer->LoadMap("coverage"), 0);

		m_pServer->m_RunServer = CServer::RUNNING;

		m_pServer->m_AuthManager.Init();

		{
			int Size = GameServer()->PersistentClientDataSize();
			for(auto &Client : m_pServer->m_aClients)
			{
				Client.m_HasPersistentData = false;
				Client.m_pPersistentData = malloc(Size);
			}
		}
		m_pServer->m_pPersistentData = malloc(GameServer()->PersistentDataSize());
		EXPECT_NE(m_pServer->LoadMap("coverage"), 0);

		EXPECT_TRUE(pEngineHttp->Init(std::chrono::seconds{2})) << "Failed to initialize the HTTP client";

		pServer->m_NetServer.SetCallbacks(
			CServer::NewClientCallback,
			CServer::NewClientNoAuthCallback,
			CServer::ClientRejoinCallback,
			CServer::DelClientCallback, pServer);

		pServer->m_Econ.Init(pServer->Config(), pServer->Console(), &pServer->m_ServerBan);

		pServer->m_Fifo.Init(pServer->Console(), pServer->Config()->m_SvInputFifo, CFGFLAG_SERVER);
		m_pServer->Antibot()->Init();
		GameServer()->OnInit(nullptr);
		pServer->ReadAnnouncementsFile();
		pServer->InitMaplist();
	}

	~GameWorld() override
	{
		m_pServer->m_Econ.Shutdown();
		m_pServer->m_Fifo.Shutdown();
		m_pGameServer->OnShutdown(nullptr);
		m_pServer->DbPool()->OnShutdown();

		g_Config = m_ConfigBackup;
	}
};

//<schnupp>
TEST_F(GameWorld, DiscordRconRespectsRoleInNestedCommands)
{
	IConsole *pConsole = m_pServer->Console();
	pConsole->Register("test_admin_output", "", CFGFLAG_SERVER, [](IConsole::IResult *, void *pUser) {
		static_cast<IConsole *>(pUser)->Print(IConsole::OUTPUT_LEVEL_STANDARD, "test", "admin output");
	}, pConsole, "Test admin-only output");
	pConsole->Register("test_nested_output", "", CFGFLAG_SERVER, [](IConsole::IResult *, void *pUser) {
		static_cast<IConsole *>(pUser)->ExecuteLine("test_admin_output", IConsole::CLIENT_ID_NO_GAME);
	}, pConsole, "Test nested console access");
	pConsole->ExecuteLine("access_level test_nested_output moderator", IConsole::CLIENT_ID_UNSPECIFIED);

	const auto Direct = m_pServer->ExecuteDiscordRcon(AUTHED_MOD, "123", "test_admin_output");
	const auto Nested = m_pServer->ExecuteDiscordRcon(AUTHED_MOD, "123", "test_nested_output");
	const auto Admin = m_pServer->ExecuteDiscordRcon(AUTHED_ADMIN, "123", "test_nested_output");
	EXPECT_NE(Direct.find("Access for command test_admin_output denied."), std::string::npos);
	EXPECT_NE(Nested.find("Access for command test_admin_output denied."), std::string::npos);
	EXPECT_EQ(Admin, "admin output\n");
	EXPECT_FALSE(m_pServer->m_DiscordRconActive);
}
//</schnupp>

TEST_F(GameWorld, DebugDummiesConnectAndDrop)
{
	g_Config.m_DbgDummies = 2;
	m_pServer->UpdateDebugDummies(false);

	const int FirstDummy = m_pServer->MaxClients() - 1;
	const int SecondDummy = m_pServer->MaxClients() - 2;
	EXPECT_TRUE(m_pServer->ClientIngame(FirstDummy));
	EXPECT_TRUE(m_pServer->ClientIngame(SecondDummy));

	g_Config.m_DbgDummies = 1;
	m_pServer->UpdateDebugDummies(false);

	EXPECT_TRUE(m_pServer->ClientIngame(FirstDummy));
	EXPECT_FALSE(m_pServer->ClientIngame(SecondDummy));
}

//<schnupp>
TEST_F(GameWorld, GhostPrivacyFollowsRconRoles)
{
	g_Config.m_DbgDummies = 3;
	m_pServer->UpdateDebugDummies(false);
	const int Ghost = m_pServer->MaxClients() - 1;
	const int Moderator = Ghost - 1;
	const int Player = Ghost - 2;
	m_pServer->m_aClients[Ghost].m_DebugDummy = false;
	m_pServer->m_aClients[Ghost].m_DiscordAuthLevel = AUTHED_ADMIN;
	m_pServer->m_aClients[Moderator].m_DiscordAuthLevel = AUTHED_MOD;
	EXPECT_TRUE(m_pServer->m_aClients[Ghost].IncludedInServerInfo());

	m_pServer->SetGhost(Ghost, true);
	EXPECT_FALSE(m_pServer->m_aClients[Ghost].IncludedInServerInfo());
	EXPECT_FALSE(m_pServer->CanSeePlayer(Player, Ghost));
	EXPECT_FALSE(m_pServer->CanSeePlayer(Moderator, Ghost));
	EXPECT_TRUE(m_pServer->CanSeePlayer(Ghost, Ghost));
	int TranslatedId = Ghost;
	EXPECT_FALSE(m_pServer->Translate(TranslatedId, Player));
	const char *pGhostName = m_pServer->ClientName(Ghost);
	EXPECT_FALSE(GameServer()->FindClientIdByName(pGhostName, Moderator).has_value());
	EXPECT_TRUE(GameServer()->m_pController->CanJoinTeam(TEAM_GAME, Ghost, nullptr, 0));
	CPlayer *pGhost = GameServer()->m_apPlayers[Ghost];
	pGhost->SetTeam(TEAM_GAME, false);
	GameServer()->m_pController->OnPlayerConnect(pGhost);
	pGhost->Tick();
	EXPECT_EQ(pGhost->GetTeam(), TEAM_GAME);
	CCharacter *pCharacter = GameServer()->GetPlayerChar(Ghost);
	ASSERT_NE(pCharacter, nullptr);
	EXPECT_FALSE(pCharacter->CanSnapCharacter(Player));
	EXPECT_FALSE(pCharacter->CanSnapCharacter(Moderator));
	pCharacter->Teams()->m_Core.Team(Player, TEAM_SUPER);
	EXPECT_FALSE(pCharacter->CanCollide(Player));
	EXPECT_FALSE(pCharacter->Teams()->m_Core.CanKeepHook(Ghost, Player));
	EXPECT_EQ(pCharacter->SwitchTeam(), NUM_DDRACE_TEAMS + Ghost);

	m_pServer->m_aClients[Ghost].m_DiscordAuthLevel = AUTHED_NO;
	EXPECT_FALSE(m_pServer->CanSeePlayer(Moderator, Ghost));
	const int Key = m_pServer->m_AuthManager.AddKey("ghost-test", "test-password", RoleName::MODERATOR);
	ASSERT_GE(Key, 0);
	m_pServer->m_aClients[Ghost].m_AuthKey = Key;
	EXPECT_TRUE(m_pServer->CanSeePlayer(Moderator, Ghost));
	EXPECT_FALSE(m_pServer->CanSeePlayer(Player, Ghost));
	m_pServer->SetGhost(Ghost, false);
	EXPECT_TRUE(m_pServer->m_aClients[Ghost].IncludedInServerInfo());
	EXPECT_TRUE(m_pServer->CanSeePlayer(Player, Ghost));
	m_pServer->m_aClients[Ghost].m_DebugDummy = true;
}

TEST_F(GameWorld, GhostSettingPersistsThroughAccountLogin)
{
	m_pServer->DbPool()->RegisterSqliteDatabase(CDbConnectionPool::WRITE, ":memory:");
	CAccountStore Store(*m_pServer);
	Store.Init();
	const auto WaitFor = [](auto Done) {
		for(int i = 0; i < 1000 && !Done(); ++i)
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		return Done();
	};
	ASSERT_TRUE(WaitFor([&Store] {
		Store.Tick();
		return Store.Ready();
	}));
	auto pRegister = Store.WriteAccount({"GhostTest", "123", "127.0.0.1"}, true, true);
	ASSERT_TRUE(WaitFor([&] { return pRegister->m_Completed.load(); }));
	ASSERT_TRUE(pRegister->m_Success && pRegister->m_Matched);

	auto pEnable = Store.WriteGhost("ghosttest", true);
	ASSERT_TRUE(WaitFor([&] { return pEnable->m_Completed.load(); }));
	ASSERT_TRUE(pEnable->m_Success && pEnable->m_Matched);
	auto pLogin = Store.WriteAccount({"GhostTest", "123", "127.0.0.2"}, false, true);
	ASSERT_TRUE(WaitFor([&] { return pLogin->m_Completed.load(); }));
	ASSERT_TRUE(pLogin->m_Success && pLogin->m_Matched);
	EXPECT_TRUE(pLogin->m_Account.m_Ghost);

	auto pDiscord = Store.LookupDiscord("123");
	ASSERT_NE(pDiscord, nullptr);
	ASSERT_TRUE(WaitFor([&] { return pDiscord->m_Completed.load(); }));
	ASSERT_TRUE(pDiscord->m_Success);
	EXPECT_TRUE(pDiscord->m_Account.m_Ghost);

	auto pDisable = Store.WriteGhost("GhostTest", false);
	ASSERT_TRUE(WaitFor([&] { return pDisable->m_Completed.load(); }));
	ASSERT_TRUE(pDisable->m_Success && pDisable->m_Matched);
	auto pAccount = Store.LookupAccount("GhostTest");
	ASSERT_NE(pAccount, nullptr);
	ASSERT_TRUE(WaitFor([&] { return pAccount->m_Completed.load(); }));
	ASSERT_TRUE(pAccount->m_Success);
	EXPECT_FALSE(pAccount->m_Account.m_Ghost);
}
//</schnupp>

TEST_F(GameWorld, ClosestCharacter)
{
	CNetObj_PlayerInput Input = {};
	CCharacter *pChr1 = new(0) CCharacter(&GameServer()->m_World, Input);
	pChr1->m_Pos = vec2(0, 0);
	GameServer()->m_World.InsertEntity(pChr1);

	CCharacter *pChr2 = new(1) CCharacter(&GameServer()->m_World, Input);
	pChr2->m_Pos = vec2(10, 10);
	GameServer()->m_World.InsertEntity(pChr2);

	CCharacter *pClosest = GameServer()->m_World.ClosestCharacter(vec2(1, 1), 20, nullptr);
	EXPECT_EQ(pClosest, pChr1);
}

TEST_F(GameWorld, IntersectEntity)
{
	CNetObj_PlayerInput Input = {};
	CCharacter *pChrLeft = new(0) CCharacter(&GameServer()->m_World, Input);
	pChrLeft->m_Pos = vec2(15, 10);
	GameServer()->m_World.InsertEntity(pChrLeft);

	CCharacter *pChrRight = new(1) CCharacter(&GameServer()->m_World, Input);
	pChrRight->m_Pos = vec2(16, 10);
	GameServer()->m_World.InsertEntity(pChrRight);

	float Radius = 5.0f;
	vec2 IntersectAt;
	CCharacter *pIntersectedChar;

	// both tees are exactly on the line
	// if we go intersect left to right we find the left one

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(10, 10), // intersect from
		vec2(20, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		nullptr, // pNotThis
		-1, // CollideWith
		nullptr /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, pChrLeft);

	// if we intersect right to left we find the right one

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(20, 10), // intersect from
		vec2(10, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		nullptr, // pNotThis
		-1, // CollideWith
		nullptr /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, pChrRight);

	// but not if we ignore the right one

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(20, 10), // intersect from
		vec2(10, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		pChrRight, // pNotThis
		-1, // CollideWith
		nullptr /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, pChrLeft);

	// or we force find the left one

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(20, 10), // intersect from
		vec2(10, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		nullptr, // pNotThis
		-1, // CollideWith
		pChrLeft /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, pChrLeft);

	// pNotThis == pThisOnly => nullptr

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(20, 10), // intersect from
		vec2(10, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		pChrLeft, // pNotThis
		-1, // CollideWith
		pChrLeft /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, nullptr);

	// the tee closer to the start of the intersection line
	// will not be matched if it is further than Radius away
	// from the line

	vec2 CloserToFromButTooFarFromLine = vec2(11, 11 + Radius + pChrLeft->GetProximityRadius());
	pChrLeft->SetPosition(CloserToFromButTooFarFromLine);
	pChrLeft->m_Pos = CloserToFromButTooFarFromLine;

	pIntersectedChar = (CCharacter *)GameServer()->m_World.IntersectEntity(
		vec2(10, 10), // intersect from
		vec2(20, 10), // intersect to
		Radius,
		CGameWorld::ENTTYPE_CHARACTER,
		IntersectAt,
		nullptr, // pNotThis
		-1, // CollideWith
		nullptr /* pThisOnly */);
	EXPECT_EQ(pIntersectedChar, pChrRight);
}

static bool FindFreeHorizontalSegment(const CCollision *pCollision, float Length, vec2 &OutFrom)
{
	for(int y = 2; y < pCollision->GetHeight() - 2; y++)
	{
		for(int x = 2; x < pCollision->GetWidth() - 2; x++)
		{
			const vec2 From((x + 0.5f) * 32.0f, (y + 0.5f) * 32.0f);
			if(pCollision->IntersectLine(From, From + vec2(Length, 0.0f), nullptr, nullptr) != 0)
				continue;
			bool Free = true;
			for(float Offset = 0.0f; Offset <= Length && Free; Offset += 16.0f)
			{
				const int Index = pCollision->GetPureMapIndex(From + vec2(Offset, 0.0f));
				Free = pCollision->GetTileIndex(Index) == 0 && pCollision->GetFrontTileIndex(Index) == 0 &&
				       pCollision->IsTeleport(Index) == 0 && pCollision->IsTeleportWeapon(Index) == 0;
			}
			if(Free)
			{
				OutFrom = From;
				return true;
			}
		}
	}
	return false;
}

TEST_F(GameWorld, LaserOfPlayerWithoutCharacterHitsOthers)
{
	vec2 From;
	ASSERT_TRUE(FindFreeHorizontalSegment(GameServer()->Collision(), 200.0f, From));
	g_Config.m_SvHit = 1;

	g_Config.m_DbgDummies = 1;
	m_pServer->UpdateDebugDummies(false);
	GameServer()->OnTick();
	CCharacter *pTarget = GameServer()->GetPlayerChar(m_pServer->MaxClients() - 1);
	ASSERT_NE(pTarget, nullptr);
	pTarget->m_Pos = From + vec2(150.0f, 0.0f);
	pTarget->Freeze(10);
	ASSERT_NE(pTarget->m_FreezeTime, 0);

	g_Config.m_DbgDummies = 2;
	m_pServer->UpdateDebugDummies(false);
	const int OwnerId = m_pServer->MaxClients() - 2;
	ASSERT_EQ(GameServer()->GetPlayerChar(OwnerId), nullptr);

	new CLaser(&GameServer()->m_World, From, vec2(1.0f, 0.0f), 800.0f, OwnerId, WEAPON_LASER);

	EXPECT_EQ(pTarget->m_FreezeTime, 0); // NOLINT(clang-analyzer-unix.Malloc)
}

TEST_F(GameWorld, BasicTick)
{
	int ClientId = 0;
	bool Afk = true;
	int LastWhisperTo = -1;
	const int StartTeam = GameServer()->m_pController->GetAutoTeam(ClientId);
	GameServer()->CreatePlayer(ClientId, StartTeam, Afk, LastWhisperTo);

	GameServer()->OnTick();
}

TEST_F(GameWorld, CharacterEmote)
{
	int ClientId = 0;
	bool Afk = true;
	int LastWhisperTo = -1;
	GameServer()->CreatePlayer(ClientId, TEAM_GAME, Afk, LastWhisperTo);
	CPlayer *pPlayer = GameServer()->m_apPlayers[ClientId];
	pPlayer->ForceSpawn(vec2(0, 0));
	CCharacter *pChr = pPlayer->GetCharacter();
	ASSERT_NE(pChr, nullptr);

	// afk
	pPlayer->SetAfk(true);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_BLINK);

	// not afk
	pPlayer->SetAfk(false);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_NORMAL);

	// frozen
	pChr->Freeze(10);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_BLINK);

	// frozen and paused
	pPlayer->Pause(CPlayer::PAUSE_PAUSED, true);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_NORMAL);

	// ninja jetpack
	pPlayer->Pause(CPlayer::PAUSE_NONE, true);
	pChr->Unfreeze();
	pPlayer->m_NinjaJetpack = true;
	pChr->m_NinjaJetpack = true;
	pChr->SetJetpack(true);
	pChr->SetActiveWeapon(WEAPON_GUN);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_HAPPY);

	// /emote angry 3 chat command
	pChr->SetEmote(EMOTE_ANGRY, GameServer()->Server()->Tick() + GameServer()->Server()->TickSpeed() * 3);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_ANGRY);

	// /emote angry 3 chat command and frozen
	pChr->Freeze(10);
	ASSERT_EQ(pChr->DetermineEyeEmote(), EMOTE_ANGRY);
}

TEST(Tunings, OutOfRangeBecomesIntMin)
{
	const float IntMin = std::numeric_limits<int>::min() / 100.0f;
	CTuneParam Param;
	EXPECT_EQ((float)(Param = 555555555555555.0f), IntMin);
	EXPECT_EQ((float)(Param = -555555555555555.0f), IntMin);
	EXPECT_EQ((float)(Param = std::numeric_limits<float>::quiet_NaN()), IntMin);
	EXPECT_EQ((float)(Param = 0.5f), 0.5f);
}
