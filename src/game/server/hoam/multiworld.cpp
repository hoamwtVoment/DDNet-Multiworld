#include "multiworld.h"

#include "../entities/character.h"
#include "../gamecontroller.h"
#include "../player.h"

#include <antibot/antibot_data.h>

#include <base/dbg.h>
#include <base/log.h>
#include <base/mem.h>
#include <base/secure.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/console.h>
#include <engine/engine.h>
#include <engine/map.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include <algorithm>
#include <cstdlib>
#include <limits>

thread_local const CMultiWorldGameServer *CMultiWorldGameServer::ms_pActiveMultiWorld;
thread_local int CMultiWorldGameServer::ms_ActiveWorldId = -1;

void CMultiWorldGameServer::CPerformanceSamples::Add(int64_t Value)
{
	m_aValues[m_Next] = Value;
	m_Next = (m_Next + 1) % MAX_SAMPLES;
	m_Count = std::min(m_Count + 1, MAX_SAMPLES);
}

int64_t CMultiWorldGameServer::CPerformanceSamples::Latest() const
{
	return m_Count == 0 ? 0 : m_aValues[(m_Next + MAX_SAMPLES - 1) % MAX_SAMPLES];
}

double CMultiWorldGameServer::CPerformanceSamples::Average() const
{
	if(m_Count == 0)
		return 0.0;
	int64_t Total = 0;
	for(size_t i = 0; i < m_Count; i++)
		Total += m_aValues[i];
	return (double)Total / m_Count;
}

int64_t CMultiWorldGameServer::CPerformanceSamples::Percentile(double Percent) const
{
	if(m_Count == 0)
		return 0;
	std::vector<int64_t> vValues(m_aValues.begin(), m_aValues.begin() + m_Count);
	std::sort(vValues.begin(), vValues.end());
	const size_t Index = std::min((size_t)(Percent * (m_Count - 1) + 0.5), m_Count - 1);
	return vValues[Index];
}

int64_t CMultiWorldGameServer::CPerformanceSamples::Maximum() const
{
	if(m_Count == 0)
		return 0;
	return *std::max_element(m_aValues.begin(), m_aValues.begin() + m_Count);
}

CMultiWorldGameServer::CActiveWorldScope::CActiveWorldScope(CMultiWorldGameServer *pMultiWorld, int WorldId) :
	m_pMultiWorld(pMultiWorld),
	m_pPreviousActiveMultiWorld(ms_pActiveMultiWorld),
	m_pPreviousConfig(GetGameConfig()),
	m_PreviousWorldId(ms_ActiveWorldId),
	m_WorldId(WorldId)
{
	const int64_t Start = time_get_nanoseconds().count();
	CWorld *pWorld = m_pMultiWorld->FindWorld(WorldId);
	SetGameConfig(pWorld && WorldId != 0 ? &pWorld->m_Config : &g_Config);
	ms_pActiveMultiWorld = m_pMultiWorld;
	ms_ActiveWorldId = WorldId;
	m_pMultiWorld->RecordConfigSwitch(m_WorldId, time_get_nanoseconds().count() - Start);
}

CMultiWorldGameServer::CActiveWorldScope::~CActiveWorldScope()
{
	const int64_t Start = time_get_nanoseconds().count();
	SetGameConfig(m_pPreviousConfig);
	ms_pActiveMultiWorld = m_pPreviousActiveMultiWorld;
	ms_ActiveWorldId = m_PreviousWorldId;
	m_pMultiWorld->RecordConfigSwitch(m_WorldId, time_get_nanoseconds().count() - Start);
}

CMultiWorldGameServer::CMultiWorldGameServer()
{
	CWorld MainWorld;
	MainWorld.m_Id = 0;
	MainWorld.m_MaxPlayers = MAX_CLIENTS;
	MainWorld.m_pGame = std::make_unique<CGameContext>();
	MainWorld.m_Config = g_Config;
	m_Worlds.emplace(0, std::move(MainWorld));
	m_aClientWorldIds.fill(0);
	m_aChangingWorlds.fill(false);
	m_aReconnectFeedback.fill(EReconnectFeedback::NONE);
	m_aReconnectFeedbackWorld.fill(0);
	m_aExpandedWorldVoteIds.fill(-1);
	m_vActiveWorldIds.reserve(MAX_CLIENTS);
}

CMultiWorldGameServer::~CMultiWorldGameServer() = default;

CMultiWorldGameServer::CWorld *CMultiWorldGameServer::FindWorld(int WorldId)
{
	auto It = m_Worlds.find(WorldId);
	return It == m_Worlds.end() ? nullptr : &It->second;
}

const CMultiWorldGameServer::CWorld *CMultiWorldGameServer::FindWorld(int WorldId) const
{
	auto It = m_Worlds.find(WorldId);
	return It == m_Worlds.end() ? nullptr : &It->second;
}

CGameContext *CMultiWorldGameServer::Context(int WorldId)
{
	CWorld *pWorld = FindWorld(WorldId);
	return pWorld ? pWorld->m_pGame.get() : nullptr;
}

const CGameContext *CMultiWorldGameServer::Context(int WorldId) const
{
	const CWorld *pWorld = FindWorld(WorldId);
	return pWorld ? pWorld->m_pGame.get() : nullptr;
}

CGameContext *CMultiWorldGameServer::ContextForClient(int ClientId)
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return Context(0);
	CGameContext *pContext = Context(m_aClientWorldIds[ClientId]);
	return pContext ? pContext : Context(0);
}

const CGameContext *CMultiWorldGameServer::ContextForClient(int ClientId) const
{
	if(ClientId < 0 || ClientId >= MAX_CLIENTS)
		return Context(0);
	const CGameContext *pContext = Context(m_aClientWorldIds[ClientId]);
	return pContext ? pContext : Context(0);
}

CGameContext *CMultiWorldGameServer::ContextForCommand(int ClientId)
{
	if(ClientId >= 0 && ClientId < MAX_CLIENTS)
		return ContextForClient(ClientId);
	const int ActiveId = ActiveWorldId();
	if(ActiveId >= 0)
	{
		CGameContext *pActive = Context(ActiveId);
		if(pActive)
			return pActive;
	}
	return Context(0);
}

const CGameContext *CMultiWorldGameServer::ContextForCommand(int ClientId) const
{
	return const_cast<CMultiWorldGameServer *>(this)->ContextForCommand(ClientId);
}

bool CMultiWorldGameServer::InitializeWorld(CWorld &World)
{
	if(World.m_IsRedirect)
		return true;
	BeginWorldTaskGeneration(World);
	if(World.m_Id == 0)
	{
		World.m_MapName = World.m_pGame->Map()->FullName();
		World.m_Initialized = true;
		return true;
	}

	World.m_pGame->SetMultiWorldContext(this, World.m_Id, false, m_pServer, m_pConfigManager, &World.m_Config, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	bool SharedMap = false;
	for(auto &[OtherWorldId, OtherWorld] : m_Worlds)
	{
		if(OtherWorldId == World.m_Id || !OtherWorld.m_Initialized || !OtherWorld.m_pGame->Map()->IsLoaded())
			continue;
		if(str_comp_nocase(OtherWorld.m_MapName.c_str(), World.m_MapName.c_str()) != 0 &&
			str_comp_nocase(OtherWorld.m_pGame->Map()->FullName(), World.m_MapName.c_str()) != 0)
			continue;
		World.m_pGame->m_pSharedMapContext = OtherWorld.m_pGame.get();
		World.m_pGame->m_pMap = OtherWorld.m_pGame->m_pMap;
		SharedMap = true;
		break;
	}
	if(!SharedMap && World.m_pGame->Map()->IsLoaded())
		World.m_pGame->m_pMap = CreateMap();
	if(!SharedMap && !World.m_pGame->LoadWorldMap(World.m_MapName.c_str()))
	{
		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "failed to load map '%s' for world %d", World.m_MapName.c_str(), World.m_Id);
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
		InvalidateWorldTasks(World);
		return false;
	}
	if(!static_cast<CServer *>(m_pServer)->RegisterWorldMap(World.m_Id, World.m_pGame->Map()))
	{
		InvalidateWorldTasks(World);
		return false;
	}

	CActiveWorldScope Scope(this, World.m_Id);
	World.m_pGame->OnInit(nullptr);
	World.m_Initialized = true;
	return true;
}

void CMultiWorldGameServer::ShutdownWorld(CWorld &World)
{
	InvalidateWorldTasks(World);
	if(World.m_IsRedirect || !World.m_Initialized)
		return;
	CActiveWorldScope Scope(this, World.m_Id);
	World.m_pGame->OnShutdown(nullptr);
	World.m_Initialized = false;
	if(World.m_Id != 0)
		static_cast<CServer *>(m_pServer)->UnregisterWorldMap(World.m_Id);
}

void CMultiWorldGameServer::BeginWorldTaskGeneration(CWorld &World)
{
	if(World.m_TaskGeneration != 0)
		return;
	World.m_TaskGeneration = m_NextWorldTaskGeneration++;
	if(m_NextWorldTaskGeneration == 0)
		m_NextWorldTaskGeneration = 1;
}

void CMultiWorldGameServer::InvalidateWorldTasks(CWorld &World)
{
	if(World.m_TaskGeneration == 0)
		return;
	m_WorldTasks.Cancel({World.m_Id, World.m_TaskGeneration});
	World.m_TaskGeneration = 0;
}

void CMultiWorldGameServer::ProcessCompletedWorldTasks()
{
	static constexpr std::size_t MAX_COMPLETIONS_PER_TICK = 64;
	for(CWorldTaskQueue::CCompleted &Completed : m_WorldTasks.TakeCompleted(MAX_COMPLETIONS_PER_TICK))
	{
		CWorld *pWorld = FindWorld(Completed.m_Token.m_WorldId);
		if(!pWorld ||
			!pWorld->m_Initialized ||
			pWorld->m_IsRedirect ||
			pWorld->m_TaskGeneration != Completed.m_Token.m_Generation ||
			!Completed.m_MainThread)
		{
			continue;
		}

		CActiveWorldScope Scope(this, pWorld->m_Id);
		Completed.m_MainThread(*pWorld->m_pGame);
	}
}

int CMultiWorldGameServer::NextWorldId() const
{
	int WorldId = 1;
	while(FindWorld(WorldId))
		WorldId++;
	return WorldId;
}

bool CMultiWorldGameServer::AddWorld(int WorldId, const char *pMapName, int MaxPlayers)
{
	if(WorldId <= 0 || FindWorld(WorldId))
		return false;

	CWorld World;
	World.m_Id = WorldId;
	const int ServerMaxPlayers = std::clamp(g_Config.m_SvMaxClients, 1, (int)MAX_CLIENTS);
	World.m_MaxPlayers = std::clamp(MaxPlayers, 1, ServerMaxPlayers);
	if(pMapName && pMapName[0])
		World.m_MapName = pMapName;
	else if(Context(0)->Map()->IsLoaded())
		World.m_MapName = Context(0)->Map()->FullName();
	else
		World.m_MapName = g_Config.m_SvMap;
	World.m_pGame = std::make_unique<CGameContext>();
	World.m_Config = GameConfig();
	auto [It, Inserted] = m_Worlds.emplace(WorldId, std::move(World));
	if(!Inserted)
		return false;
	BeginWorldTaskGeneration(It->second);
	if(m_Initialized && !InitializeWorld(It->second))
	{
		InvalidateWorldTasks(It->second);
		m_Worlds.erase(It);
		return false;
	}
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::AddRedirectWorld(int Port, int WorldId, const char *pDisplayName)
{
	if(Port <= 0 || Port > 65535 || WorldId <= 0 || FindWorld(WorldId) || !pDisplayName || !pDisplayName[0])
		return false;

	CWorld World;
	World.m_Id = WorldId;
	World.m_IsRedirect = true;
	World.m_RedirectPort = Port;
	World.m_RedirectName = pDisplayName;
	World.m_Config = GameConfig();
	auto [It, Inserted] = m_Worlds.emplace(WorldId, std::move(World));
	if(!Inserted)
		return false;
	BeginWorldTaskGeneration(It->second);
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::RemoveWorld(int WorldId, bool Force)
{
	if(WorldId == 0 && !Force)
		return false;
	if(WorldId == 0 && Force && !g_Config.m_SvWorldDebug)
		return false;
	if(GlobalVoteActive())
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "cannot remove a world while a global vote is active");
		return false;
	}
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
		return false;
	if(ActiveWorldId() >= 0)
	{
		m_PendingWorldRemovals[WorldId] = m_PendingWorldRemovals[WorldId] || Force;
		return true;
	}
	if(WorldId == 0)
	{
		ShutdownWorld(*pWorld);
		m_Worlds.erase(WorldId);
		for(int &ExpandedWorldId : m_aExpandedWorldVoteIds)
		{
			if(ExpandedWorldId == WorldId)
				ExpandedWorldId = -1;
		}
		return true;
	}

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(m_aClientWorldIds[ClientId] == WorldId && !Server()->ClientSlotEmpty(ClientId))
		{
			if(!MovePlayer(ClientId, 0))
			{
				Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to move every player to world 0; world was not removed");
				return false;
			}
		}
	}
	ShutdownWorld(*pWorld);
	m_Worlds.erase(WorldId);
	for(int &ExpandedWorldId : m_aExpandedWorldVoteIds)
	{
		if(ExpandedWorldId == WorldId)
			ExpandedWorldId = -1;
	}
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::SetWorldMap(int WorldId, const char *pMapName)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld || pWorld->m_IsRedirect || WorldId == 0 || !pMapName[0])
		return false;
	if(GlobalVoteActive())
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "cannot change a world map while a global vote is active");
		return false;
	}
	if(ActiveWorldId() >= 0)
	{
		m_PendingMapChanges[WorldId] = pMapName;
		return true;
	}

	std::vector<int> vClients;
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(m_aClientWorldIds[ClientId] != WorldId || Server()->ClientSlotEmpty(ClientId))
			continue;
		vClients.push_back(ClientId);
		RemoveSixupRemotePlayer(ClientId);
		if(pWorld->m_pGame->PlayerExists(ClientId))
		{
			CActiveWorldScope Scope(this, WorldId);
			pWorld->m_pGame->OnClientDrop(ClientId, "reloading world map");
			pWorld->m_pGame->m_World.RemoveEntitiesFromPlayer(ClientId);
		}
	}

	ShutdownWorld(*pWorld);
	const CConfig WorldConfig = pWorld->m_Config;
	pWorld->m_MapName = pMapName;
	pWorld->m_pGame = std::make_unique<CGameContext>();
	pWorld->m_Config = WorldConfig;
	pWorld->m_pGame->SetMultiWorldContext(this, WorldId, false, m_pServer, m_pConfigManager, &pWorld->m_Config, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	BeginWorldTaskGeneration(*pWorld);
	const bool Initialized = !m_Initialized || InitializeWorld(*pWorld);
	if(!Initialized)
		InvalidateWorldTasks(*pWorld);

	auto *pServer = static_cast<CServer *>(m_pServer);
	for(const int ClientId : vClients)
	{
		if(Server()->ClientSlotEmpty(ClientId))
			continue;
		m_aExpandedWorldVoteIds[ClientId] = -1;
		if(Initialized)
		{
			// Keep the logical and engine world IDs unchanged. Only restart the
			// stock client's map handshake for the new map generation.
			m_aClientWorldIds[ClientId] = WorldId;
			m_aReconnectFeedback[ClientId] = EReconnectFeedback::NONE;
			pServer->SetClientWorldId(ClientId, WorldId);
		}
		else
		{
			m_aClientWorldIds[ClientId] = 0;
			m_aReconnectFeedback[ClientId] = EReconnectFeedback::UNAVAILABLE;
			m_aReconnectFeedbackWorld[ClientId] = WorldId;
			pServer->SetClientWorldId(ClientId, 0);
		}
		pServer->RejoinClientWorld(ClientId);
	}

	RefreshWorldVoteMenus();
	UpdateSixupRemoteRosters();
	return Initialized;
}

void CMultiWorldGameServer::RequestWorldMapChange(int WorldId, const char *pMapName)
{
	if(!pMapName || !pMapName[0])
		return;

	if(WorldId == 0)
	{
		Server()->ChangeMap(pMapName);
		return;
	}

	if(FindWorld(WorldId))
		m_PendingMapChanges[WorldId] = pMapName;
}

bool CMultiWorldGameServer::SetWorldMaxPlayers(int WorldId, int MaxPlayers)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
		return false;
	const int ServerMaxPlayers = std::clamp(g_Config.m_SvMaxClients, 1, (int)MAX_CLIENTS);
	pWorld->m_MaxPlayers = std::clamp(MaxPlayers, 1, ServerMaxPlayers);
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::SetWorldAllowPlayerInvites(int WorldId, bool Allow)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
		return false;
	pWorld->m_AllowPlayerInvites = Allow;
	return true;
}

bool CMultiWorldGameServer::SetWorldAllowPlayerDirectJoin(int WorldId, bool Allow)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
		return false;
	pWorld->m_AllowPlayerDirectJoin = Allow;
	return true;
}

int CMultiWorldGameServer::WorldPlayerCount(int WorldId) const
{
	int Count = 0;
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(m_aClientWorldIds[ClientId] == WorldId && !Server()->ClientSlotEmpty(ClientId))
			Count++;
	}
	return Count;
}

void CMultiWorldGameServer::RecordConfigSwitch(int WorldId, int64_t Nanoseconds)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(pWorld)
		pWorld->m_ConfigSwitchTimes.Add(Nanoseconds);
}

void CMultiWorldGameServer::SendPerformanceStats(int ClientId, int WorldId)
{
	const CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
	{
		if(ClientId >= 0)
			ContextForClient(ClientId)->SendChatTarget(ClientId, "World not found.");
		else
			Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "World not found.");
		return;
	}

	auto SendLine = [&](const char *pText) {
		if(ClientId >= 0)
			ContextForClient(ClientId)->SendChatTarget(ClientId, pText);
		else
			Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", pText);
	};
	const auto Milliseconds = [](double Nanoseconds) { return Nanoseconds / 1000000.0; };

	char aBuf[256];
	if(pWorld->m_IsRedirect)
	{
		str_format(aBuf, sizeof(aBuf), "World %d [redirect] name='%s' port=%d", WorldId, pWorld->m_RedirectName.c_str(), pWorld->m_RedirectPort);
		SendLine(aBuf);
		return;
	}

	str_format(aBuf, sizeof(aBuf), "World %d [%s] players=%d/%d entities=%d",
		WorldId,
		pWorld->m_Sleeping ? "sleeping" : "awake",
		WorldPlayerCount(WorldId),
		pWorld->m_MaxPlayers,
		pWorld->m_pGame->m_World.NumEntities());
	SendLine(aBuf);

	const CWorldTaskQueue::CStats TaskStats = m_WorldTasks.Stats({WorldId, pWorld->m_TaskGeneration});
	str_format(aBuf, sizeof(aBuf), "Async tasks: active=%llu ready=%llu generation=%llu",
		(unsigned long long)TaskStats.m_Active,
		(unsigned long long)TaskStats.m_Ready,
		(unsigned long long)pWorld->m_TaskGeneration);
	SendLine(aBuf);

	const double CurrentTick = pWorld->m_Sleeping ? 0.0 : Milliseconds(pWorld->m_TickTimes.Latest());
	str_format(aBuf, sizeof(aBuf), "Tick ms: current=%.3f avg=%.3f p95=%.3f p99=%.3f max=%.3f",
		CurrentTick,
		Milliseconds(pWorld->m_TickTimes.Average()),
		Milliseconds(pWorld->m_TickTimes.Percentile(0.95)),
		Milliseconds(pWorld->m_TickTimes.Percentile(0.99)),
		Milliseconds(pWorld->m_TickTimes.Maximum()));
	SendLine(aBuf);

	str_format(aBuf, sizeof(aBuf), "Snap ms: current=%.3f avg=%.3f p95=%.3f p99=%.3f max=%.3f",
		Milliseconds(pWorld->m_SnapTimes.Latest()),
		Milliseconds(pWorld->m_SnapTimes.Average()),
		Milliseconds(pWorld->m_SnapTimes.Percentile(0.95)),
		Milliseconds(pWorld->m_SnapTimes.Percentile(0.99)),
		Milliseconds(pWorld->m_SnapTimes.Maximum()));
	SendLine(aBuf);

	str_format(aBuf, sizeof(aBuf), "Config switch ms: current=%.3f avg=%.3f p95=%.3f p99=%.3f max=%.3f",
		Milliseconds(pWorld->m_ConfigSwitchTimes.Latest()),
		Milliseconds(pWorld->m_ConfigSwitchTimes.Average()),
		Milliseconds(pWorld->m_ConfigSwitchTimes.Percentile(0.95)),
		Milliseconds(pWorld->m_ConfigSwitchTimes.Percentile(0.99)),
		Milliseconds(pWorld->m_ConfigSwitchTimes.Maximum()));
	SendLine(aBuf);
}

void CMultiWorldGameServer::PrintWorld(const CWorld &World) const
{
	char aBuf[512];
	if(World.m_IsRedirect)
	{
		str_format(aBuf, sizeof(aBuf), "id=%d type=redirect port=%d display_name='%s' allow_invite=%d allow_direct_join=%d",
			World.m_Id,
			World.m_RedirectPort,
			World.m_RedirectName.c_str(),
			World.m_AllowPlayerInvites,
			World.m_AllowPlayerDirectJoin);
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
		return;
	}
	str_format(aBuf, sizeof(aBuf), "id=%d map='%s' players=%d/%d initialized=%d sleeping=%d allow_invite=%d allow_direct_join=%d",
		World.m_Id,
		World.m_MapName.c_str(),
		WorldPlayerCount(World.m_Id),
		World.m_MaxPlayers,
		World.m_Initialized,
		World.m_Sleeping,
		World.m_AllowPlayerInvites,
		World.m_AllowPlayerDirectJoin);
	Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
}

bool CMultiWorldGameServer::SameWorld(int ClientId1, int ClientId2) const
{
	return in_range(ClientId1, 0, MAX_CLIENTS - 1) && in_range(ClientId2, 0, MAX_CLIENTS - 1) &&
	       m_aClientWorldIds[ClientId1] == m_aClientWorldIds[ClientId2];
}

int CMultiWorldGameServer::FindClientByNameGlobal(const char *pName) const
{
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(!Server()->ClientSlotEmpty(ClientId) && str_comp_nocase(Server()->ClientName(ClientId), pName) == 0)
			return ClientId;
	}
	return -1;
}

CPlayer *CMultiWorldGameServer::Player(int ClientId)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || Server()->ClientSlotEmpty(ClientId))
		return nullptr;
	CGameContext *pContext = ContextForClient(ClientId);
	return pContext ? pContext->m_apPlayers[ClientId] : nullptr;
}

const CPlayer *CMultiWorldGameServer::Player(int ClientId) const
{
	return const_cast<CMultiWorldGameServer *>(this)->Player(ClientId);
}

bool CMultiWorldGameServer::TryResumeTimedOutPlayer(int ClientId, const char *pTimeoutCode)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1))
		return false;

	const int CurrentWorldId = ClientWorldId(ClientId);
	for(int TimedOutId = 0; TimedOutId < Server()->MaxClients(); TimedOutId++)
	{
		if(TimedOutId == ClientId)
			continue;

		CPlayer *pTimedOutPlayer = Player(TimedOutId);
		if(!pTimedOutPlayer || str_comp(pTimedOutPlayer->m_aTimeoutCode, pTimeoutCode))
			continue;

		const int TimedOutWorldId = ClientWorldId(TimedOutId);
		if(!Server()->SetTimedOut(TimedOutId, ClientId))
			continue;

		CGameContext *pTimedOutContext = Context(TimedOutWorldId);
		if(TimedOutWorldId != CurrentWorldId)
		{
			static_cast<CServer *>(m_pServer)->RejoinClientWorld(TimedOutId, true);
		}
		else if(pTimedOutContext && pTimedOutPlayer->GetCharacter())
		{
			CActiveWorldScope Scope(this, TimedOutWorldId);
			pTimedOutContext->SendTuningParams(TimedOutId, pTimedOutPlayer->GetCharacter()->m_TuneZone);
		}
		return true;
	}
	return false;
}

bool CMultiWorldGameServer::AnyVoteActive() const
{
	for(const auto &[WorldId, World] : m_Worlds)
	{
		if(World.m_Initialized && World.m_pGame->m_VoteCloseTime)
			return true;
	}
	return false;
}

bool CMultiWorldGameServer::GlobalVoteActive() const
{
	const CGameContext *pMain = Context(0);
	return pMain && pMain->m_VoteGlobal && pMain->m_VoteCloseTime;
}

void CMultiWorldGameServer::SendGlobalChat(const char *pText, int VersionFlags)
{
	CNetMsg_Sv_Chat Msg;
	Msg.m_Team = 0;
	Msg.m_ClientId = -1;
	Msg.m_pMessage = pText;

	if(g_Config.m_SvDemoChat)
		Server()->SendPackMsg(&Msg, MSGFLAG_NOSEND, SERVER_DEMO_CLIENT);

	for(int ClientId = 0; ClientId < Server()->MaxClients(); ClientId++)
	{
		const CPlayer *pPlayer = Player(ClientId);
		if(!pPlayer || pPlayer->m_DND)
			continue;
		const bool CorrectProtocol = (Server()->IsSixup(ClientId) && (VersionFlags & CGameContext::FLAG_SIXUP)) ||
					     (!Server()->IsSixup(ClientId) && (VersionFlags & CGameContext::FLAG_SIX));
		if(CorrectProtocol)
			Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ClientId);
	}
}

void CMultiWorldGameServer::SendGlobalPlayerChat(int ClientId, const char *pText)
{
	char aGlobalText[256];
	str_format(aGlobalText, sizeof(aGlobalText), "[Global] %s", pText);
	char aFallbackText[256];
	str_format(aFallbackText, sizeof(aFallbackText), "%s: %s", Server()->ClientName(ClientId), aGlobalText);

	log_info("chat", "global %d:%s: %s", ClientId, Server()->ClientName(ClientId), pText);
	for(int TargetId = 0; TargetId < Server()->MaxClients(); TargetId++)
	{
		const CPlayer *pTarget = Player(TargetId);
		if(!pTarget || pTarget->m_DND)
			continue;

		CNetMsg_Sv_Chat Msg;
		Msg.m_Team = 0;
		if(SameWorld(ClientId, TargetId) || g_Config.m_SvWorldShowSpectators)
		{
			Msg.m_ClientId = ClientId;
			Msg.m_pMessage = aGlobalText;
		}
		else
		{
			// Without the virtual cross-world spectator roster the stock
			// client may not know the sender ID, so use a system chat fallback.
			Msg.m_ClientId = -1;
			Msg.m_pMessage = aFallbackText;
		}
		Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, TargetId);
	}
}

void CMultiWorldGameServer::CallGlobalManagementVote(const CNetMsg_Cl_CallVote *pMsg, int ClientId)
{
	CGameContext *pCallerContext = ContextForClient(ClientId);
	CGameContext *pMain = Context(0);
	CPlayer *pCaller = Player(ClientId);
	if(!pCallerContext || !pMain || !pCaller)
		return;

	if(AnyVoteActive())
	{
		pCallerContext->SendChatTarget(ClientId, "Wait for the current vote to end before calling a global vote.");
		return;
	}
	if(pCaller->GetTeam() == TEAM_SPECTATORS || !pCaller->GetCharacter())
	{
		pCallerContext->SendChatTarget(ClientId, "You must be an active player to call a global management vote.");
		return;
	}

	const NETADDR *pAddr = Server()->ClientAddr(ClientId);
	std::optional<CMute> Muted = pCallerContext->m_VoteMutes.IsMuted(pAddr, true);
	if(!Muted.has_value())
		Muted = pCallerContext->m_Mutes.IsMuted(pAddr, true);
	if(Muted.has_value())
	{
		char aBuf[96];
		str_format(aBuf, sizeof(aBuf), "You are not permitted to vote for the next %d seconds.", Muted->SecondsLeft());
		pCallerContext->SendChatTarget(ClientId, aBuf);
		return;
	}

	pMain->m_VoteGlobal = true;
	{
		CActiveWorldScope Scope(this, 0);
		pMain->OnCallVoteNetMessage(pMsg, ClientId);
	}
	if(!pMain->m_VoteCloseTime)
		pMain->m_VoteGlobal = false;
}

void CMultiWorldGameServer::CastGlobalVote(const CNetMsg_Cl_Vote *pMsg, int ClientId)
{
	CGameContext *pMain = Context(0);
	if(!pMain || !GlobalVoteActive() || !Player(ClientId))
		return;
	CActiveWorldScope Scope(this, 0);
	pMain->OnVoteNetMessage(pMsg, ClientId);
}

void CMultiWorldGameServer::OnGlobalVoteClientDrop(int ClientId)
{
	CGameContext *pMain = Context(0);
	if(!pMain || !GlobalVoteActive())
		return;
	if(pMain->m_VoteEnforce == CGameContext::VOTE_ENFORCE_YES ||
		pMain->m_VoteEnforce == CGameContext::VOTE_ENFORCE_YES_ADMIN)
	{
		return;
	}
	pMain->AbortVoteKickOnDisconnect(ClientId);
	if((pMain->IsKickVote() || pMain->IsSpecVote()) && pMain->m_VoteVictim == ClientId)
		pMain->m_VoteEnforce = CGameContext::VOTE_ENFORCE_ABORT;
	pMain->m_VoteUpdate = true;
	if(pMain->m_VoteCreator == ClientId)
		pMain->m_VoteCreator = -1;
}

bool CMultiWorldGameServer::SpectatePlayer(int ClientId, int DelayMinutes)
{
	CGameContext *pContext = ContextForClient(ClientId);
	CPlayer *pPlayer = Player(ClientId);
	if(!pContext || !pPlayer)
		return false;

	if(pPlayer->GetTeam() == TEAM_SPECTATORS)
		return true;

	CActiveWorldScope Scope(this, pContext->WorldId());
	pPlayer->Pause(CPlayer::PAUSE_NONE, false);
	pPlayer->m_TeamChangeTick = Server()->Tick() + Server()->TickSpeed() * std::max(0, DelayMinutes) * 60;
	pContext->m_pController->DoTeamChange(pPlayer, TEAM_SPECTATORS, true);
	pPlayer->Pause(CPlayer::PAUSE_NONE, true);
	return true;
}

bool CMultiWorldGameServer::MovePlayer(int ClientId, int WorldId, bool FromMenu)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || Server()->ClientSlotEmpty(ClientId))
		return false;
	if(GlobalVoteActive())
	{
		ContextForClient(ClientId)->SendChatTarget(ClientId, "Wait for the global vote to end before changing worlds.");
		return false;
	}
	CWorld *pTarget = FindWorld(WorldId);
	if(!pTarget || (!pTarget->m_IsRedirect && !pTarget->m_Initialized))
	{
		ContextForClient(ClientId)->SendChatTarget(ClientId, "World is unavailable.");
		return false;
	}
	if(pTarget->m_IsRedirect)
	{
		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "redirecting client %d through world %d to port %d%s", ClientId, WorldId, pTarget->m_RedirectPort, FromMenu ? " via vote menu" : "");
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
		Server()->RedirectClient(ClientId, pTarget->m_RedirectPort);
		return true;
	}
	if(m_aClientWorldIds[ClientId] == WorldId)
	{
		ContextForClient(ClientId)->SendChatTarget(ClientId, "You are already in this world.");
		return true;
	}
	if(WorldPlayerCount(WorldId) >= pTarget->m_MaxPlayers)
	{
		ContextForClient(ClientId)->SendChatTarget(ClientId, "World is full.");
		return false;
	}

	const int OldWorldId = m_aClientWorldIds[ClientId];
	CGameContext *pOldContext = Context(OldWorldId);
	RemoveSixupRemotePlayer(ClientId);
	m_aChangingWorlds[ClientId] = true;
	if(pOldContext && pOldContext->PlayerExists(ClientId))
	{
		CActiveWorldScope Scope(this, OldWorldId);

		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "'%s' moved to world %d", Server()->ClientName(ClientId), WorldId);
		pOldContext->SendChat(-1, TEAM_ALL, aBuf);

		pOldContext->OnClientDrop(ClientId, "changing world");
		pOldContext->m_World.RemoveEntitiesFromPlayer(ClientId);
	}

	m_aClientWorldIds[ClientId] = WorldId;
	m_aReconnectFeedback[ClientId] = EReconnectFeedback::NONE;
	m_aExpandedWorldVoteIds[ClientId] = -1;
	static_cast<CServer *>(m_pServer)->SetClientWorldId(ClientId, WorldId);
	static_cast<CServer *>(m_pServer)->RejoinClientWorld(ClientId);
	if(Server()->ClientSlotEmpty(ClientId))
	{
		m_aChangingWorlds[ClientId] = false;
		return false;
	}

	char aBuf[256];
	str_format(aBuf, sizeof(aBuf), "moving client %d from world %d to world %d%s", ClientId, OldWorldId, WorldId, FromMenu ? " via vote menu" : "");
	Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::ClientChangingWorld(int ClientId) const
{
	return in_range(ClientId, 0, MAX_CLIENTS - 1) && m_aChangingWorlds[ClientId];
}

std::string CMultiWorldGameServer::ReconnectKey(int ClientId) const
{
	// The full UDP endpoint distinguishes players behind the same NAT and the
	// main/dummy connections of one DDNet client. A quick leave/rejoin from the
	// running client keeps this endpoint stable.
	return Server()->ClientAddrString(ClientId, true);
}

void CMultiWorldGameServer::RecordReconnectState(int ClientId)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1))
		return;
	const std::string Key = ReconnectKey(ClientId);
	if(m_aClientWorldIds[ClientId] == 0)
	{
		m_ReconnectStates.erase(Key);
		return;
	}
	CReconnectState State;
	State.m_WorldId = m_aClientWorldIds[ClientId];
	State.m_DisconnectTime = time_get();
	m_ReconnectStates[Key] = State;
	ExpireReconnectStates();
}

void CMultiWorldGameServer::ExpireReconnectStates()
{
	const int64_t Now = time_get();
	// Keep expired entries for one additional day so a returning player still
	// receives the explicit "returned to world 0" feedback.
	const int64_t Retention = (int64_t)(g_Config.m_SvWorldReconnectTimeout + 24 * 60 * 60) * time_freq();
	for(auto It = m_ReconnectStates.begin(); It != m_ReconnectStates.end();)
	{
		if(Now - It->second.m_DisconnectTime > Retention)
			It = m_ReconnectStates.erase(It);
		else
			++It;
	}

	while(m_ReconnectStates.size() > 4096)
	{
		auto Oldest = std::min_element(m_ReconnectStates.begin(), m_ReconnectStates.end(), [](const auto &Left, const auto &Right) {
			return Left.second.m_DisconnectTime < Right.second.m_DisconnectTime;
		});
		if(Oldest == m_ReconnectStates.end())
			break;
		m_ReconnectStates.erase(Oldest);
	}
}

int CMultiWorldGameServer::SelectWorldForClient(int ClientId)
{
	m_aReconnectFeedback[ClientId] = EReconnectFeedback::NONE;
	m_aReconnectFeedbackWorld[ClientId] = 0;
	int WorldId = 0;
	auto It = m_ReconnectStates.find(ReconnectKey(ClientId));
	if(It != m_ReconnectStates.end())
	{
		const CReconnectState State = It->second;
		m_ReconnectStates.erase(It);
		m_aReconnectFeedbackWorld[ClientId] = State.m_WorldId;
		const int64_t TimeoutTicks = (int64_t)g_Config.m_SvWorldReconnectTimeout * time_freq();
		if(State.m_WorldId == 0)
		{
			WorldId = 0;
		}
		else if(TimeoutTicks <= 0 || time_get() - State.m_DisconnectTime > TimeoutTicks)
		{
			m_aReconnectFeedback[ClientId] = EReconnectFeedback::EXPIRED;
		}
		else
		{
			const CWorld *pWorld = FindWorld(State.m_WorldId);
			if(pWorld && pWorld->m_Initialized && WorldPlayerCount(State.m_WorldId) < pWorld->m_MaxPlayers)
			{
				WorldId = State.m_WorldId;
				m_aReconnectFeedback[ClientId] = EReconnectFeedback::RESTORED;
			}
			else
			{
				m_aReconnectFeedback[ClientId] = EReconnectFeedback::UNAVAILABLE;
			}
		}
	}
	m_aClientWorldIds[ClientId] = WorldId;
	return WorldId;
}

void CMultiWorldGameServer::SendReconnectFeedback(int ClientId)
{
	char aBuf[256];
	switch(m_aReconnectFeedback[ClientId])
	{
	case EReconnectFeedback::RESTORED:
		str_format(aBuf, sizeof(aBuf), "Restored your previous world %d.", m_aReconnectFeedbackWorld[ClientId]);
		break;
	case EReconnectFeedback::EXPIRED:
		str_format(aBuf, sizeof(aBuf), "Your previous world %d expired; returned to main world 0.", m_aReconnectFeedbackWorld[ClientId]);
		break;
	case EReconnectFeedback::UNAVAILABLE:
		str_format(aBuf, sizeof(aBuf), "Your previous world %d is unavailable or full; returned to main world 0.", m_aReconnectFeedbackWorld[ClientId]);
		break;
	default:
		return;
	}
	ContextForClient(ClientId)->SendChatTarget(ClientId, aBuf);
	m_aReconnectFeedback[ClientId] = EReconnectFeedback::NONE;
}

int CMultiWorldGameServer::WorldVoteOptionCount(int ClientId) const
{
	int Count = (int)m_Worlds.size();
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1))
		return Count;
	const int ExpandedWorldId = m_aExpandedWorldVoteIds[ClientId];
	const CWorld *pExpandedWorld = FindWorld(ExpandedWorldId);
	if(!pExpandedWorld)
		return Count;

	// Every world has an enter action. Map worlds also have reload, and every
	// non-main world has delete. Debug actions require RCON authentication.
	Count += 1;
	if(!pExpandedWorld->m_IsRedirect)
		Count += 1;
	if(ExpandedWorldId != 0)
		Count += 1;
	return Count;
}

bool CMultiWorldGameServer::FormatWorldVoteDescription(int ClientId, int Index, char *pBuffer, int BufferSize) const
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || Index < 0)
		return false;
	const int ExpandedWorldId = m_aExpandedWorldVoteIds[ClientId];

	for(const auto &[WorldId, World] : m_Worlds)
	{
		if(Index-- == 0)
		{
			if(World.m_IsRedirect)
			{
				str_format(pBuffer, BufferSize, "[WORLD %d] %s -> :%d [REDIRECT]", WorldId, World.m_RedirectName.c_str(), World.m_RedirectPort);
				return true;
			}

			str_format(pBuffer, BufferSize, "[WORLD %d] %s %d/%d [%s]", WorldId, World.m_MapName.c_str(), WorldPlayerCount(WorldId), World.m_MaxPlayers, World.m_Sleeping ? "SLEEPING" : "AWAKE");

			int Shown = 0;
			for(int PlayerId = 0; PlayerId < MAX_CLIENTS && Shown < 3; PlayerId++)
			{
				if(m_aClientWorldIds[PlayerId] != WorldId || Server()->ClientSlotEmpty(PlayerId) || !Server()->ClientName(PlayerId)[0])
					continue;
				str_append(pBuffer, Shown == 0 ? " | " : ",", BufferSize);
				str_append(pBuffer, Server()->ClientName(PlayerId), BufferSize);
				Shown++;
			}
			return true;
		}
		if(ExpandedWorldId != WorldId)
			continue;
		if(Index-- == 0)
		{
			str_format(pBuffer, BufferSize, "- [ENTER WORLD %d]", WorldId);
			return true;
		}
		if(!World.m_IsRedirect && Index-- == 0)
		{
			str_format(pBuffer, BufferSize, "- [RELOAD WORLD %d] %s", WorldId, World.m_MapName.c_str());
			return true;
		}
		if(WorldId != 0 && Index-- == 0)
		{
			str_format(pBuffer, BufferSize, "- [DELETE WORLD %d]", WorldId);
			return true;
		}
	}
	return false;
}

bool CMultiWorldGameServer::HandleWorldVoteOption(int ClientId, const char *pDescription)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || !pDescription)
		return false;

	for(const auto &[WorldId, World] : m_Worlds)
	{
		char aPrefix[64];
		str_format(aPrefix, sizeof(aPrefix), "[WORLD %d]", WorldId);
		if(str_startswith(pDescription, aPrefix))
		{
			m_aExpandedWorldVoteIds[ClientId] = m_aExpandedWorldVoteIds[ClientId] == WorldId ? -1 : WorldId;
			ResetClientVoteMenu(ClientId);
			return true;
		}
		str_format(aPrefix, sizeof(aPrefix), "- [ENTER WORLD %d]", WorldId);
		if(str_startswith(pDescription, aPrefix))
		{
			m_aExpandedWorldVoteIds[ClientId] = -1;
			MovePlayer(ClientId, WorldId, true);
			return true;
		}
		str_format(aPrefix, sizeof(aPrefix), "- [RELOAD WORLD %d]", WorldId);
		if(str_startswith(pDescription, aPrefix))
		{
			if(World.m_IsRedirect)
				return true;
			if(!Server()->IsRconAuthed(ClientId))
			{
				ContextForClient(ClientId)->SendChatTarget(ClientId, "This world debug action requires RCON authentication.");
				return true;
			}
			if(WorldId == 0)
			{
				if(GlobalVoteActive())
					ContextForClient(ClientId)->SendChatTarget(ClientId, "Wait for the global vote to end before reloading world 0.");
				else
					Server()->ReloadMap();
			}
			else
			{
				SetWorldMap(WorldId, World.m_MapName.c_str());
			}
			return true;
		}
		str_format(aPrefix, sizeof(aPrefix), "- [DELETE WORLD %d]", WorldId);
		if(str_startswith(pDescription, aPrefix))
		{
			if(!Server()->IsRconAuthed(ClientId))
			{
				ContextForClient(ClientId)->SendChatTarget(ClientId, "This world debug action requires RCON authentication.");
				return true;
			}
			RemoveWorld(WorldId);
			return true;
		}
	}
	return false;
}

void CMultiWorldGameServer::ResetClientVoteMenu(int ClientId)
{
	CGameContext *pContext = ContextForClient(ClientId);
	if(!pContext || !pContext->m_apPlayers[ClientId])
		return;
	CNetMsg_Sv_VoteClearOptions Msg;
	Server()->SendPackMsg(&Msg, MSGFLAG_VITAL, ClientId);
	pContext->m_apPlayers[ClientId]->m_SendVoteIndex = 0;
}

void CMultiWorldGameServer::ClearWorldInvite(int ClientId)
{
	if(in_range(ClientId, 0, MAX_CLIENTS - 1))
		m_aWorldInvites[ClientId] = CWorldInvite();
}

bool CMultiWorldGameServer::InvitePlayer(int TargetId, int InviterId, int WorldId, bool AdminInvite)
{
	CGameContext *pInviterContext = ContextForCommand(InviterId);
	if(!Player(TargetId))
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "invalid world invitation target");
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "Invalid player to invite.");
		return false;
	}
	if(TargetId == InviterId)
	{
		pInviterContext->SendChatTarget(InviterId, "You cannot invite yourself.");
		return false;
	}
	const CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld || (!pWorld->m_IsRedirect && !pWorld->m_Initialized))
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world invitation target world is unavailable");
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That world is unavailable.");
		return false;
	}
	if(!AdminInvite && !pWorld->m_AllowPlayerInvites)
	{
		pInviterContext->SendChatTarget(InviterId, "Player invitations are disabled in this world.");
		return false;
	}
	if(WorldPlayerCount(WorldId) >= pWorld->m_MaxPlayers)
	{
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That world is full.");
		else
			Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world invitation target world is full");
		return false;
	}
	if(ClientWorldId(TargetId) == WorldId)
	{
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That player is already in the requested world.");
		else
			Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "player is already in the requested world");
		return false;
	}

	const CWorldInvite PreviousInvite = m_aWorldInvites[TargetId];
	if(PreviousInvite.m_Active && Player(PreviousInvite.m_InviterId))
		ContextForClient(PreviousInvite.m_InviterId)->SendChatTarget(PreviousInvite.m_InviterId, "Your previous world invitation was replaced.");

	CWorldInvite &Invite = m_aWorldInvites[TargetId];
	Invite.m_Active = true;
	Invite.m_InviterId = InviterId;
	Invite.m_WorldId = WorldId;
	Invite.m_ExpireTime = time_get() + time_freq() * 60;
	Invite.m_AdminInvite = AdminInvite;

	char aTargetMessage[256];
	if(InviterId >= 0)
		str_format(aTargetMessage, sizeof(aTargetMessage), "'%s' invited you to world %d. Use /worldinvite accept or /worldinvite decline within 60 seconds.", Server()->ClientName(InviterId), WorldId);
	else
		str_format(aTargetMessage, sizeof(aTargetMessage), "The server invited you to world %d. Use /worldinvite accept or /worldinvite decline within 60 seconds.", WorldId);
	ContextForClient(TargetId)->SendChatTarget(TargetId, aTargetMessage);

	char aFeedback[160];
	str_format(aFeedback, sizeof(aFeedback), "Invited '%s' to world %d.", Server()->ClientName(TargetId), WorldId);
	if(InviterId >= 0)
		pInviterContext->SendChatTarget(InviterId, aFeedback);
	else
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aFeedback);
	return true;
}

void CMultiWorldGameServer::ExpireWorldInvites()
{
	const int64_t Now = time_get();
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		const CWorldInvite Invite = m_aWorldInvites[ClientId];
		if(!Invite.m_Active || Now <= Invite.m_ExpireTime)
			continue;

		ClearWorldInvite(ClientId);
		if(Player(ClientId))
			ContextForClient(ClientId)->SendChatTarget(ClientId, "Your world invitation expired.");
		if(Player(Invite.m_InviterId))
		{
			char aBuf[128];
			str_format(aBuf, sizeof(aBuf), "Your world invitation for '%s' expired.", Server()->ClientName(ClientId));
			ContextForClient(Invite.m_InviterId)->SendChatTarget(Invite.m_InviterId, aBuf);
		}
	}
}

void CMultiWorldGameServer::RefreshWorldVoteMenus()
{
	if(!m_Initialized)
		return;
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(Server()->ClientIngame(ClientId))
			ResetClientVoteMenu(ClientId);
	}
}

void CMultiWorldGameServer::SendRemotePlayerInfos(int SnappingClient)
{
	if(!g_Config.m_SvWorldShowSpectators || SnappingClient < 0)
		return;
	const int SnappingWorld = ClientWorldId(SnappingClient);
	for(const auto &[WorldId, World] : m_Worlds)
	{
		if(WorldId == SnappingWorld || !World.m_Initialized || World.m_Sleeping)
			continue;
		for(CPlayer *pPlayer : World.m_pGame->m_apPlayers)
		{
			if(pPlayer)
				pPlayer->SnapAsWorldSpectator(SnappingClient);
		}
	}
}

void CMultiWorldGameServer::SendSixupRemoteClientInfo(int ViewerId, int TargetId)
{
	CPlayer *pTarget = Player(TargetId);
	if(!pTarget || !Server()->ClientIngame(ViewerId) || !Server()->IsSixup(ViewerId))
		return;

	protocol7::CNetMsg_Sv_ClientInfo Msg;
	Msg.m_ClientId = TargetId;
	Msg.m_Local = 0;
	Msg.m_Team = TEAM_SPECTATORS;
	Msg.m_pName = Server()->ClientName(TargetId);
	Msg.m_pClan = Server()->ClientClan(TargetId);
	Msg.m_Country = Server()->ClientCountry(TargetId);
	Msg.m_Silent = true;
	for(int Part = 0; Part < protocol7::NUM_SKINPARTS; Part++)
	{
		Msg.m_apSkinPartNames[Part] = pTarget->m_TeeInfos.m_aaSkinPartNames[Part];
		Msg.m_aUseCustomColors[Part] = pTarget->m_TeeInfos.m_aUseCustomColors[Part];
		Msg.m_aSkinPartColors[Part] = pTarget->m_TeeInfos.m_aSkinPartColors[Part];
	}
	Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ViewerId);
}

void CMultiWorldGameServer::RemoveSixupRemotePlayer(int TargetId)
{
	if(!in_range(TargetId, 0, MAX_CLIENTS - 1))
		return;

	protocol7::CNetMsg_Sv_ClientDrop Msg;
	Msg.m_ClientId = TargetId;
	Msg.m_pReason = "";
	Msg.m_Silent = true;
	for(int ViewerId = 0; ViewerId < MAX_CLIENTS; ViewerId++)
	{
		if(!m_aSixupRemoteKnown[ViewerId].test(TargetId))
			continue;
		if(Server()->ClientIngame(ViewerId) && Server()->IsSixup(ViewerId))
			Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ViewerId);
		m_aSixupRemoteKnown[ViewerId].reset(TargetId);
	}
	m_aSixupRemoteKnown[TargetId].reset();
}

void CMultiWorldGameServer::UpdateSixupRemoteRosters()
{
	for(int ViewerId = 0; ViewerId < MAX_CLIENTS; ViewerId++)
	{
		if(!Server()->ClientIngame(ViewerId) || !Server()->IsSixup(ViewerId))
		{
			m_aSixupRemoteKnown[ViewerId].reset();
			continue;
		}

		for(int TargetId = 0; TargetId < MAX_CLIENTS; TargetId++)
		{
			const bool ShouldKnow = g_Config.m_SvWorldShowSpectators &&
						TargetId != ViewerId &&
						Server()->ClientIngame(TargetId) &&
						Player(TargetId) &&
						!SameWorld(ViewerId, TargetId);
			const bool Knows = m_aSixupRemoteKnown[ViewerId].test(TargetId);
			if(ShouldKnow == Knows)
				continue;

			if(ShouldKnow)
			{
				SendSixupRemoteClientInfo(ViewerId, TargetId);
				m_aSixupRemoteKnown[ViewerId].set(TargetId);
			}
			else
			{
				protocol7::CNetMsg_Sv_ClientDrop Msg;
				Msg.m_ClientId = TargetId;
				Msg.m_pReason = "";
				Msg.m_Silent = true;
				Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_NORECORD, ViewerId);
				m_aSixupRemoteKnown[ViewerId].reset(TargetId);
			}
		}
	}
}

void CMultiWorldGameServer::RefreshSixupRemoteClientInfo(int ClientId)
{
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1))
		return;

	protocol7::CNetMsg_Sv_ClientDrop Drop;
	Drop.m_ClientId = ClientId;
	Drop.m_pReason = "";
	Drop.m_Silent = true;
	for(int ViewerId = 0; ViewerId < MAX_CLIENTS; ViewerId++)
	{
		if(!m_aSixupRemoteKnown[ViewerId].test(ClientId) || !Server()->ClientIngame(ViewerId) || !Server()->IsSixup(ViewerId))
			continue;
		Server()->SendPackMsg(&Drop, MSGFLAG_VITAL | MSGFLAG_NORECORD, ViewerId);
		SendSixupRemoteClientInfo(ViewerId, ClientId);
	}
	RefreshWorldVoteMenus();
}

void CMultiWorldGameServer::OnConsoleInit()
{
	m_pServer = Kernel()->RequestInterface<IServer>();
	m_pConfigManager = Kernel()->RequestInterface<IConfigManager>();
	m_pConsole = Kernel()->RequestInterface<IConsole>();
	m_pEngine = Kernel()->RequestInterface<IEngine>();
	m_pStorage = Kernel()->RequestInterface<IStorage>();
	m_pAntibot = Kernel()->RequestInterface<IAntibot>();

	CGameContext *pMain = Context(0);
	pMain->SetMultiWorldContext(this, 0, true, m_pServer, m_pConfigManager, &g_Config, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	pMain->OnConsoleInit();

	Console()->Register("world_add", "?s[world id or map] ?s[map or max players] ?i[max players]", CFGFLAG_SERVER, ConWorldAdd, this, "Create an isolated world; the optional world ID goes first, otherwise the smallest available ID is used");
	Console()->Register("world_addredirect", "i[port] i[world id] r[display name]", CFGFLAG_SERVER, ConWorldAddRedirect, this, "Create a world entry that redirects players to another port");
	Console()->Register("world_remove", "i[world id] ?i[force]", CFGFLAG_SERVER, ConWorldRemove, this, "Remove a world and move its players to world 0; force allows removing world 0 for crash testing");
	Console()->Register("world_list", "", CFGFLAG_SERVER, ConWorldList, this, "List all worlds");
	Console()->Register("world_info", "i[world id]", CFGFLAG_SERVER, ConWorldInfo, this, "Show world details");
	Console()->Register("world_moveplayer", "v[id] i[world id]", CFGFLAG_SERVER, ConWorldMovePlayer, this, "Move a player to a world");
	Console()->Register("world_setmap", "i[world id] r[map]", CFGFLAG_SERVER, ConWorldSetMap, this, "Change a non-main world's map");
	Console()->Register("world_setmaxplayers", "i[world id] i[max players]", CFGFLAG_SERVER, ConWorldSetMaxPlayers, this, "Set a world's player limit");
	Console()->Register("world_setallowinvite", "i[world id] i[allow]", CFGFLAG_SERVER, ConWorldSetAllowInvite, this, "Allow ordinary players to invite others to a world");
	Console()->Register("world_setallowjoin", "i[world id] i[allow]", CFGFLAG_SERVER, ConWorldSetAllowJoin, this, "Allow ordinary players to join a world directly");
	Console()->Register("world_join", "i[world id]", CFGFLAG_CHAT | CFGFLAG_SERVER, ConWorldJoin, this, "Join a multi-world world");
	Console()->Register("world_spectateplayer", "i[client id] ?i[delay minutes]", CFGFLAG_SERVER, ConWorldSpectatePlayer, this, "Move a player in any world to spectators");
	Console()->Register("world_invite", "v[id] ?i[world id]", CFGFLAG_SERVER, ConWorldInvite, this, "Invite a player to a world");
	Console()->Register("worldinvite", "r[action or player]", CFGFLAG_CHAT, ConWorldInviteResponse, this, "Invite a player to your world, or accept/decline a pending invitation");
	Console()->Register("worldstats", "?i[world id]", CFGFLAG_CHAT | CFGFLAG_SERVER, ConWorldStats, this, "Show multi-world performance statistics");
	Console()->Register("global", "r[text]", CFGFLAG_CHAT | CFGFLAG_NONTEEHISTORIC, ConGlobal, this, "Send a public chat message to every world");
	Console()->Chain("sv_world_debug", ConchainWorldDebug, this);
	Console()->Chain("sv_world_show_spectators", ConchainWorldShowSpectators, this);
}

void CMultiWorldGameServer::OnInit(const void *pPersistentData)
{
	const bool MainWorldOnlyReload = pPersistentData && m_MainWorldOnlyReload;
	CWorld &Main = m_Worlds.at(0);
	BeginWorldTaskGeneration(Main);
	{
		CActiveWorldScope Scope(this, 0);
		Main.m_pGame->OnInit(pPersistentData);
	}
	Main.m_MapName = Main.m_pGame->Map()->FullName();
	Main.m_MaxPlayers = Server()->MaxClients();
	Main.m_Initialized = true;
	m_Initialized = true;

	if(!MainWorldOnlyReload)
	{
		for(auto &[WorldId, World] : m_Worlds)
		{
			if(WorldId != 0 && !World.m_IsRedirect)
				InitializeWorld(World);
		}
	}

	// The engine sends its first MAP_CHANGE before OnInit during a main-map
	// full reload. Child worlds have just been rebuilt in that case, so pin
	// every child client to the newly registered map generation and resend the
	// handshake. A normal world-0 map change preserves child contexts and
	// clients entirely, therefore they must not receive MAP_CHANGE.
	if(pPersistentData && !MainWorldOnlyReload)
	{
		auto *pServer = static_cast<CServer *>(m_pServer);
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		{
			if(Server()->ClientSlotEmpty(ClientId))
				continue;

			const int WorldId = m_aClientWorldIds[ClientId];
			if(WorldId == 0)
				continue;

			const CWorld *pWorld = FindWorld(WorldId);
			if(!pWorld || !pWorld->m_Initialized)
			{
				m_aReconnectFeedback[ClientId] = EReconnectFeedback::UNAVAILABLE;
				m_aReconnectFeedbackWorld[ClientId] = WorldId;
				m_aClientWorldIds[ClientId] = 0;
				pServer->SetClientWorldId(ClientId, 0);
			}
			else
			{
				pServer->SetClientWorldId(ClientId, WorldId);
			}
			pServer->RejoinClientWorld(ClientId);
		}
	}
	else if(MainWorldOnlyReload)
	{
		RefreshWorldVoteMenus();
	}
	m_MainWorldOnlyReload = false;
}

bool CMultiWorldGameServer::OnMapChange(char *pNewMapName, int MapNameSize)
{
	m_MainWorldOnlyReload = m_Initialized && Server()->Tick() < MAX_TICK;
	CGameContext *pMain = Context(0);
	if(!pMain->OnMapChange(pNewMapName, MapNameSize))
	{
		m_MainWorldOnlyReload = false;
		return false;
	}
	if(pMain->m_pMap.use_count() > 1)
	{
		m_pPreviousMainMap = pMain->m_pMap;
		pMain->m_pMap = CreateMap();
	}
	return true;
}

void CMultiWorldGameServer::OnMapLoadResult(bool Success)
{
	if(m_pPreviousMainMap)
	{
		if(!Success)
			Context(0)->m_pMap = m_pPreviousMainMap;
		m_pPreviousMainMap.reset();
	}
	if(!Success)
		m_MainWorldOnlyReload = false;
}

void CMultiWorldGameServer::OnShutdown(void *pPersistentData)
{
	const bool MainWorldOnlyReload = pPersistentData && m_MainWorldOnlyReload;
	if(MainWorldOnlyReload)
	{
		// World-0 viewers lose their client roster during MAP_CHANGE. Child
		// viewers keep theirs because their network state is untouched.
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		{
			if(m_aClientWorldIds[ClientId] == 0)
				m_aSixupRemoteKnown[ClientId].reset();
		}
	}
	else
	{
		for(auto &Known : m_aSixupRemoteKnown)
			Known.reset();
		for(auto It = m_Worlds.rbegin(); It != m_Worlds.rend(); ++It)
		{
			if(It->first == 0)
				continue;
			ShutdownWorld(It->second);
		}
	}
	CWorld &Main = m_Worlds.at(0);
	InvalidateWorldTasks(Main);
	if(Main.m_Initialized)
	{
		CActiveWorldScope Scope(this, 0);
		Main.m_pGame->OnShutdown(pPersistentData);
		Main.m_Initialized = false;
	}
	if(!MainWorldOnlyReload)
		m_Initialized = false;
}

void CMultiWorldGameServer::OnTick()
{
	ProcessCompletedWorldTasks();
	ExpireWorldInvites();
	ExpireReconnectStates();

	m_vActiveWorldIds.clear();
	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(!Server()->ClientSlotEmpty(ClientId))
			m_vActiveWorldIds.push_back(m_aClientWorldIds[ClientId]);
	}
	if(g_Config.m_SvWorldReconnectTimeout > 0)
	{
		const int64_t Now = time_get();
		const int64_t Timeout = (int64_t)g_Config.m_SvWorldReconnectTimeout * time_freq();
		for(const auto &[Key, State] : m_ReconnectStates)
		{
			if(Now - State.m_DisconnectTime <= Timeout)
				m_vActiveWorldIds.push_back(State.m_WorldId);
		}
	}
	std::sort(m_vActiveWorldIds.begin(), m_vActiveWorldIds.end());
	m_vActiveWorldIds.erase(std::unique(m_vActiveWorldIds.begin(), m_vActiveWorldIds.end()), m_vActiveWorldIds.end());

	bool SleepStateChanged = false;
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_Initialized)
			continue;
		const bool Sleeping = !std::binary_search(m_vActiveWorldIds.begin(), m_vActiveWorldIds.end(), WorldId) &&
				      !World.m_pGame->m_VoteCloseTime;
		if(World.m_Sleeping != Sleeping)
		{
			World.m_Sleeping = Sleeping;
			SleepStateChanged = true;
		}
		if(World.m_Sleeping)
			continue;

		const int64_t Start = time_get_nanoseconds().count();
		{
			CActiveWorldScope Scope(this, WorldId);
			World.m_pGame->OnTick();
		}
		World.m_TickTimes.Add(time_get_nanoseconds().count() - Start);
	}

	const auto PendingWorldRemovals = std::move(m_PendingWorldRemovals);
	m_PendingWorldRemovals.clear();
	const auto PendingMapChanges = std::move(m_PendingMapChanges);
	m_PendingMapChanges.clear();
	for(const auto &[WorldId, Force] : PendingWorldRemovals)
		RemoveWorld(WorldId, Force);
	for(const auto &[WorldId, MapName] : PendingMapChanges)
	{
		if(!PendingWorldRemovals.contains(WorldId))
			SetWorldMap(WorldId, MapName.c_str());
	}

	if(SleepStateChanged)
		RefreshWorldVoteMenus();
}

bool CMultiWorldGameServer::QueueWorldTask(int WorldId, CWorldTaskQueue::FWorker Worker)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld || !pWorld->m_Initialized || pWorld->m_IsRedirect || pWorld->m_TaskGeneration == 0)
		return false;
	const CConfig &Config = WorldId == 0 ? g_Config : pWorld->m_Config;
	return m_WorldTasks.Submit(m_pEngine, {WorldId, pWorld->m_TaskGeneration}, Config, std::move(Worker));
}

void CMultiWorldGameServer::OnSnap(int ClientId, bool GlobalSnap, bool RecordingDemo)
{
	const int WorldId = ClientId < 0 ? 0 : ClientWorldId(ClientId);
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld || !pWorld->m_Initialized || pWorld->m_Sleeping)
		return;
	const int64_t Start = time_get_nanoseconds().count();
	if(ClientId < 0)
	{
		CActiveWorldScope Scope(this, WorldId);
		pWorld->m_pGame->OnSnap(ClientId, GlobalSnap, RecordingDemo);
	}
	else
	{
		CActiveWorldScope Scope(this, WorldId);
		pWorld->m_pGame->OnSnap(ClientId, GlobalSnap, RecordingDemo);
		SendRemotePlayerInfos(ClientId);
	}
	pWorld->m_SnapTimes.Add(time_get_nanoseconds().count() - Start);
}

void CMultiWorldGameServer::OnPostGlobalSnap()
{
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_Initialized || World.m_Sleeping)
			continue;
		CActiveWorldScope Scope(this, WorldId);
		World.m_pGame->OnPostGlobalSnap();
	}
}

void CMultiWorldGameServer::OnMessage(int MsgId, CUnpacker *pUnpacker, int ClientId)
{
	CGameContext *pContext = ContextForClient(ClientId);
	CActiveWorldScope Scope(this, pContext->WorldId());
	pContext->OnMessage(MsgId, pUnpacker, ClientId);
}

bool CMultiWorldGameServer::OnClientDataPersist(int ClientId, void *pData)
{
	return ContextForClient(ClientId)->OnClientDataPersist(ClientId, pData);
}

void CMultiWorldGameServer::OnClientConnected(int ClientId, void *pPersistentData)
{
	m_aExpandedWorldVoteIds[ClientId] = -1;
	CGameContext *pContext = ContextForClient(ClientId);
	CActiveWorldScope Scope(this, pContext->WorldId());
	pContext->OnClientConnected(ClientId, pPersistentData);
}

void CMultiWorldGameServer::OnClientEnter(int ClientId)
{
	CGameContext *pContext = ContextForClient(ClientId);
	const int WorldId = pContext->WorldId();
	const bool ChangedWorld = m_aChangingWorlds[ClientId];
	{
		CActiveWorldScope Scope(this, WorldId);
		pContext->OnClientEnter(ClientId);
	}
	if(pContext->PlayerExists(ClientId))
	{
		if(ChangedWorld)
		{
			char aBuf[512];
			str_format(aBuf, sizeof(aBuf), "'%s' entered world %d", Server()->ClientName(ClientId), WorldId);
			pContext->SendChat(-1, TEAM_ALL, aBuf);
		}
	}
	m_aChangingWorlds[ClientId] = false;
	if(GlobalVoteActive() && pContext != Context(0))
	{
		Context(0)->SendVoteSet(ClientId);
		Context(0)->m_VoteUpdate = true;
	}
	SendReconnectFeedback(ClientId);
	RefreshWorldVoteMenus();
	UpdateSixupRemoteRosters();
}

void CMultiWorldGameServer::OnClientMapReloaded(int ClientId)
{
	CGameContext *pContext = ContextForClient(ClientId);
	{
		CActiveWorldScope Scope(this, pContext->WorldId());
		pContext->OnClientMapReloaded(ClientId);
	}
	if(GlobalVoteActive() && pContext != Context(0))
		Context(0)->SendVoteSet(ClientId);
	RefreshWorldVoteMenus();
	UpdateSixupRemoteRosters();
}

void CMultiWorldGameServer::OnClientDrop(int ClientId, const char *pReason)
{
	RecordReconnectState(ClientId);
	OnGlobalVoteClientDrop(ClientId);
	RemoveSixupRemotePlayer(ClientId);

	// Conversation targets use the global client ID namespace. Clear stale
	// references in every world before this slot can be reused by another
	// connection.
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_pGame)
			continue;
		for(CPlayer *pPlayer : World.m_pGame->m_apPlayers)
		{
			if(pPlayer && pPlayer->m_LastWhisperTo == ClientId)
				pPlayer->m_LastWhisperTo = -1;
		}
	}

	const CWorldInvite TargetInvite = m_aWorldInvites[ClientId];
	ClearWorldInvite(ClientId);
	if(TargetInvite.m_Active && Player(TargetInvite.m_InviterId))
	{
		char aBuf[128];
		str_format(aBuf, sizeof(aBuf), "'%s' disconnected; the world invitation was canceled.", Server()->ClientName(ClientId));
		ContextForClient(TargetInvite.m_InviterId)->SendChatTarget(TargetInvite.m_InviterId, aBuf);
	}
	for(int TargetId = 0; TargetId < MAX_CLIENTS; TargetId++)
	{
		if(!m_aWorldInvites[TargetId].m_Active || m_aWorldInvites[TargetId].m_InviterId != ClientId)
			continue;
		ClearWorldInvite(TargetId);
		if(Player(TargetId))
			ContextForClient(TargetId)->SendChatTarget(TargetId, "The player who invited you disconnected; the world invitation was canceled.");
	}

	CGameContext *pContext = ContextForClient(ClientId);
	if(pContext->PlayerExists(ClientId))
	{
		CActiveWorldScope Scope(this, pContext->WorldId());
		pContext->OnClientDrop(ClientId, pReason);
	}
	m_aClientWorldIds[ClientId] = 0;
	m_aChangingWorlds[ClientId] = false;
	m_aExpandedWorldVoteIds[ClientId] = -1;
	RefreshWorldVoteMenus();
}

#define ROUTE_CLIENT_VOID(Method, ClientId, ...) \
	do \
	{ \
		CGameContext *pContext = ContextForClient(ClientId); \
		CActiveWorldScope Scope(this, pContext->WorldId()); \
		pContext->Method(ClientId, __VA_ARGS__); \
	} while(false)

void CMultiWorldGameServer::OnClientPrepareInput(int ClientId, void *pInput) { ROUTE_CLIENT_VOID(OnClientPrepareInput, ClientId, pInput); }
void CMultiWorldGameServer::OnClientDirectInput(int ClientId, const void *pInput) { ROUTE_CLIENT_VOID(OnClientDirectInput, ClientId, pInput); }
void CMultiWorldGameServer::OnClientPredictedInput(int ClientId, const void *pInput) { ROUTE_CLIENT_VOID(OnClientPredictedInput, ClientId, pInput); }
void CMultiWorldGameServer::OnClientPredictedEarlyInput(int ClientId, const void *pInput) { ROUTE_CLIENT_VOID(OnClientPredictedEarlyInput, ClientId, pInput); }
void CMultiWorldGameServer::PreInputClients(int ClientId, bool *pClients) { ROUTE_CLIENT_VOID(PreInputClients, ClientId, pClients); }

#undef ROUTE_CLIENT_VOID

bool CMultiWorldGameServer::IsClientReady(int ClientId) const { return ContextForClient(ClientId)->IsClientReady(ClientId); }
bool CMultiWorldGameServer::IsClientPlayer(int ClientId) const { return ContextForClient(ClientId)->IsClientPlayer(ClientId); }
bool CMultiWorldGameServer::IsClientHighBandwidth(int ClientId) const { return ContextForClient(ClientId)->IsClientHighBandwidth(ClientId); }
int CMultiWorldGameServer::PersistentDataSize() const { return Context(0)->PersistentDataSize(); }
int CMultiWorldGameServer::PersistentClientDataSize() const { return Context(0)->PersistentClientDataSize(); }
CUuid CMultiWorldGameServer::GameUuid() const { return Context(0)->GameUuid(); }
const char *CMultiWorldGameServer::GameType() const { return Context(0)->GameType(); }
const char *CMultiWorldGameServer::Version() const { return Context(0)->Version(); }
const char *CMultiWorldGameServer::NetVersion() const { return Context(0)->NetVersion(); }
IMap *CMultiWorldGameServer::Map() { return Context(0)->Map(); }
const IMap *CMultiWorldGameServer::Map() const { return Context(0)->Map(); }
IMap *CMultiWorldGameServer::MapForClient(int ClientId) { return ContextForClient(ClientId)->Map(); }
const IMap *CMultiWorldGameServer::MapForClient(int ClientId) const { return ContextForClient(ClientId)->Map(); }
int CMultiWorldGameServer::ClientWorldId(int ClientId) const { return in_range(ClientId, 0, MAX_CLIENTS - 1) ? m_aClientWorldIds[ClientId] : 0; }
CNetObjHandler *CMultiWorldGameServer::GetNetObjHandler() { return Context(0)->GetNetObjHandler(); }
protocol7::CNetObjHandler *CMultiWorldGameServer::GetNetObjHandler7() { return Context(0)->GetNetObjHandler7(); }

void CMultiWorldGameServer::OnPreTickTeehistorian()
{
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_Initialized || World.m_Sleeping)
			continue;
		CActiveWorldScope Scope(this, WorldId);
		World.m_pGame->OnPreTickTeehistorian();
	}
}

void CMultiWorldGameServer::OnSetAuthed(int ClientId, int Level)
{
	CGameContext *pClientContext = ContextForClient(ClientId);
	{
		CActiveWorldScope Scope(this, pClientContext->WorldId());
		pClientContext->OnSetAuthed(ClientId, Level);
	}
	if(g_Config.m_SvWorldDebug && Server()->ClientIngame(ClientId))
		ResetClientVoteMenu(ClientId);

	CGameContext *pMain = Context(0);
	if(!pMain || !GlobalVoteActive() || Level == AUTHED_NO ||
		(!pMain->IsKickVote() && !pMain->IsSpecVote()) ||
		pMain->m_VoteVictim != ClientId)
	{
		return;
	}

	const int CreatorAuth = pMain->m_VoteCreator >= 0 ? Server()->GetAuthedState(pMain->m_VoteCreator) : AUTHED_NO;
	if(pMain->m_VoteCreator == -1 || Level > CreatorAuth)
	{
		pMain->m_VoteEnforce = CGameContext::VOTE_ENFORCE_NO_ADMIN;
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "game", "Global vote aborted by authorized login.");
	}
}
bool CMultiWorldGameServer::PlayerExists(int ClientId) const { return ContextForClient(ClientId)->PlayerExists(ClientId); }
void CMultiWorldGameServer::TeehistorianRecordAntibot(const void *pData, int DataSize) { Context(0)->TeehistorianRecordAntibot(pData, DataSize); }
void CMultiWorldGameServer::TeehistorianRecordPlayerJoin(int ClientId, bool Sixup) { ContextForClient(ClientId)->TeehistorianRecordPlayerJoin(ClientId, Sixup); }
void CMultiWorldGameServer::TeehistorianRecordPlayerDrop(int ClientId, const char *pReason) { ContextForClient(ClientId)->TeehistorianRecordPlayerDrop(ClientId, pReason); }
void CMultiWorldGameServer::TeehistorianRecordPlayerRejoin(int ClientId) { ContextForClient(ClientId)->TeehistorianRecordPlayerRejoin(ClientId); }
void CMultiWorldGameServer::TeehistorianRecordPlayerName(int ClientId, const char *pName) { ContextForClient(ClientId)->TeehistorianRecordPlayerName(ClientId, pName); }
void CMultiWorldGameServer::TeehistorianRecordPlayerFinish(int ClientId, int TimeTicks) { ContextForClient(ClientId)->TeehistorianRecordPlayerFinish(ClientId, TimeTicks); }
void CMultiWorldGameServer::TeehistorianRecordTeamFinish(int TeamId, int TimeTicks) { ContextForCommand(-1)->TeehistorianRecordTeamFinish(TeamId, TimeTicks); }
void CMultiWorldGameServer::TeehistorianRecordAuthLogin(int ClientId, int Level, const char *pAuthName) { ContextForClient(ClientId)->TeehistorianRecordAuthLogin(ClientId, Level, pAuthName); }
void CMultiWorldGameServer::FillAntibot(CAntibotRoundData *pData)
{
	static constexpr int ANTIBOT_WORLD_GAP_TILES = 128;

	// The external antibot ABI exposes exactly one map. Build an ABI-compatible
	// virtual atlas and place every active local world in a separate vertical
	// region. Character positions are translated into their world's region
	// below, so collision lookups never use another world's map.
	if(!pData->m_Map.m_pTiles)
	{
		m_vAntibotWorldLayouts.clear();
		m_AntibotNextMapY = 0;
	}

	bool RebuildMap = pData->m_Map.m_pTiles == nullptr;
	for(const auto &[WorldId, World] : m_Worlds)
	{
		if(World.m_IsRedirect || !World.m_Initialized || !World.m_pGame)
			continue;

		bool HasClient = false;
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		{
			if(m_aClientWorldIds[ClientId] == WorldId && !Server()->ClientSlotEmpty(ClientId))
			{
				HasClient = true;
				break;
			}
		}
		// Keep world 0 as the stable base map, matching the stock antibot
		// behavior. Additional empty worlds are not added to the atlas.
		if(WorldId != 0 && !HasClient)
			continue;

		const int MapWidth = World.m_pGame->Collision()->GetWidth();
		const int MapHeight = World.m_pGame->Collision()->GetHeight();
		auto LayoutIt = std::find_if(m_vAntibotWorldLayouts.begin(), m_vAntibotWorldLayouts.end(), [WorldId](const CAntibotWorldLayout &Layout) {
			return Layout.m_WorldId == WorldId;
		});
		if(LayoutIt == m_vAntibotWorldLayouts.end())
		{
			CAntibotWorldLayout Layout;
			Layout.m_WorldId = WorldId;
			Layout.m_pMap = World.m_pGame->Map();
			Layout.m_MapWidth = MapWidth;
			Layout.m_MapHeight = MapHeight;
			Layout.m_ReservedWidth = MapWidth;
			Layout.m_ReservedHeight = MapHeight;
			Layout.m_OffsetY = m_AntibotNextMapY;
			m_AntibotNextMapY += MapHeight + ANTIBOT_WORLD_GAP_TILES;
			m_vAntibotWorldLayouts.push_back(Layout);
			RebuildMap = true;
		}
		else
		{
			if(MapWidth > LayoutIt->m_ReservedWidth || MapHeight > LayoutIt->m_ReservedHeight)
			{
				// Append a larger replacement region instead of moving any
				// other world's coordinates while players are active.
				LayoutIt->m_OffsetY = m_AntibotNextMapY;
				LayoutIt->m_ReservedWidth = MapWidth;
				LayoutIt->m_ReservedHeight = MapHeight;
				m_AntibotNextMapY += MapHeight + ANTIBOT_WORLD_GAP_TILES;
				RebuildMap = true;
			}
			if(LayoutIt->m_pMap != World.m_pGame->Map() ||
				LayoutIt->m_MapWidth != MapWidth ||
				LayoutIt->m_MapHeight != MapHeight)
			{
				LayoutIt->m_pMap = World.m_pGame->Map();
				LayoutIt->m_MapWidth = MapWidth;
				LayoutIt->m_MapHeight = MapHeight;
				RebuildMap = true;
			}
		}
	}

	int AtlasWidth = 0;
	for(const CAntibotWorldLayout &Layout : m_vAntibotWorldLayouts)
		AtlasWidth = std::max(AtlasWidth, Layout.m_ReservedWidth);
	const int AtlasHeight = std::max(0, m_AntibotNextMapY - ANTIBOT_WORLD_GAP_TILES);
	if(pData->m_Map.m_Width != AtlasWidth || pData->m_Map.m_Height != AtlasHeight)
		RebuildMap = true;

	if(RebuildMap)
	{
		free(pData->m_Map.m_pTiles);
		pData->m_Map.m_pTiles = nullptr;
		pData->m_Map.m_Width = AtlasWidth;
		pData->m_Map.m_Height = AtlasHeight;

		if(AtlasWidth > 0 && AtlasHeight > 0)
		{
			dbg_assert(AtlasHeight <= std::numeric_limits<int>::max() / AtlasWidth, "antibot world atlas is too large");
			const size_t AtlasSize = (size_t)AtlasWidth * AtlasHeight;
			pData->m_Map.m_pTiles = static_cast<unsigned char *>(malloc(AtlasSize));
			dbg_assert(pData->m_Map.m_pTiles != nullptr, "failed to allocate antibot world atlas");
			mem_zero(pData->m_Map.m_pTiles, AtlasSize);

			for(const CAntibotWorldLayout &Layout : m_vAntibotWorldLayouts)
			{
				CWorld *pWorld = FindWorld(Layout.m_WorldId);
				if(!pWorld || !pWorld->m_Initialized || !pWorld->m_pGame ||
					pWorld->m_pGame->Map() != Layout.m_pMap)
					continue;

				CAntibotMapData LocalMap{};
				pWorld->m_pGame->Collision()->FillAntibot(&LocalMap);
				for(int Y = 0; Y < LocalMap.m_Height; Y++)
				{
					mem_copy(
						pData->m_Map.m_pTiles + (size_t)(Layout.m_OffsetY + Y) * AtlasWidth,
						LocalMap.m_pTiles + (size_t)Y * LocalMap.m_Width,
						LocalMap.m_Width);
				}
				free(LocalMap.m_pTiles);
			}
		}
	}

	Context(0)->FillAntibot(pData);
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(WorldId == 0 || !World.m_Initialized || World.m_Sleeping)
			continue;
		for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
		{
			if(World.m_pGame->m_apPlayers[ClientId])
				World.m_pGame->FillAntibotCharacter(ClientId, &pData->m_aCharacters[ClientId]);
		}
	}

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		CAntibotCharacterData &Character = pData->m_aCharacters[ClientId];
		if(!Character.m_Alive)
			continue;
		const int WorldId = m_aClientWorldIds[ClientId];
		const auto LayoutIt = std::find_if(m_vAntibotWorldLayouts.begin(), m_vAntibotWorldLayouts.end(), [WorldId](const CAntibotWorldLayout &Layout) {
			return Layout.m_WorldId == WorldId;
		});
		if(LayoutIt != m_vAntibotWorldLayouts.end())
			Character.m_Pos.y += LayoutIt->m_OffsetY * 32.0f;
	}
}
void CMultiWorldGameServer::OnUpdatePlayerServerInfo(CJsonWriter *pJsonWriter, int ClientId) { ContextForClient(ClientId)->OnUpdatePlayerServerInfo(pJsonWriter, ClientId); }

void CMultiWorldGameServer::ConWorldAdd(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	int WorldId = pSelf->NextWorldId();
	const char *pMap = "";
	int MaxPlayers = g_Config.m_SvMaxClients;

	if(pResult->NumArguments() > 0)
	{
		int ExplicitWorldId;
		if(str_toint(pResult->GetString(0), &ExplicitWorldId))
		{
			WorldId = ExplicitWorldId;
			if(pResult->NumArguments() > 1)
				pMap = pResult->GetString(1);
			if(pResult->NumArguments() > 2)
				MaxPlayers = pResult->GetInteger(2);
		}
		else
		{
			pMap = pResult->GetString(0);
			if(pResult->NumArguments() > 2 || (pResult->NumArguments() > 1 && !str_toint(pResult->GetString(1), &MaxPlayers)))
			{
				pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "usage: world_add ?[world id] ?[map] ?[max players]");
				return;
			}
		}
	}

	if(!pSelf->AddWorld(WorldId, pMap, MaxPlayers))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to add world");
	else
	{
		char aBuf[128];
		str_format(aBuf, sizeof(aBuf), "added world %d", WorldId);
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
	}
}

void CMultiWorldGameServer::ConWorldAddRedirect(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int Port = pResult->GetInteger(0);
	const int WorldId = pResult->GetInteger(1);
	const char *pDisplayName = pResult->GetString(2);
	if(!pSelf->AddRedirectWorld(Port, WorldId, pDisplayName))
	{
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to add redirect world; port must be 1-65535, world ID must be unused and greater than 0, and display name must not be empty");
		return;
	}

	char aBuf[256];
	str_format(aBuf, sizeof(aBuf), "added redirect world %d to port %d as '%s'", WorldId, Port, pDisplayName);
	pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
}

void CMultiWorldGameServer::ConWorldRemove(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int WorldId = pResult->GetInteger(0);
	const bool Force = pResult->NumArguments() > 1 && pResult->GetInteger(1) != 0;
	const int ClientId = pResult->m_ClientId;

	if(WorldId == 0 && Force)
	{
		static const char *s_apWarnings[] = {
			"Are you sure you wanna do that?",
			"You know what you're doing, right?",
			"This is probably a bad idea.?",
			"This is your last chance to change your mind, or I'll kill you.",
			"我错了爷爷",
			"Are you trying to break the server?",
			"Bold move. Confirm?",
		};
		static const char *s_apFarewells[] = {
			"There goes your CGameContext!",
			"World 0 has been freed. Hope nobody uses it.",
			"This is all your fault...",
			"Like the grenade",
			"How",
		};

		auto SendImmediateChat = [&](int TargetId, const char *pMessage) {
			if(!in_range(TargetId, 0, MAX_CLIENTS - 1) || !pSelf->Server()->ClientIngame(TargetId))
				return;
			CNetMsg_Sv_Chat Msg;
			Msg.m_Team = 0;
			Msg.m_ClientId = -1;
			Msg.m_pMessage = pMessage;
			pSelf->Server()->SendPackMsg(&Msg, MSGFLAG_VITAL | MSGFLAG_FLUSH | MSGFLAG_NORECORD, TargetId);
		};

		if(!g_Config.m_SvWorldDebug)
		{
			SendImmediateChat(ClientId, s_apWarnings[secure_rand_below((int)(sizeof(s_apWarnings) / sizeof(s_apWarnings[0])))]);
			return;
		}

		if(!pSelf->FindWorld(0) || pSelf->GlobalVoteActive())
		{
			if(!pSelf->RemoveWorld(0, true))
				pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to remove world");
			return;
		}

		SendImmediateChat(ClientId, s_apFarewells[secure_rand_below((int)(sizeof(s_apFarewells) / sizeof(s_apFarewells[0])))]);

		char aMessage[256];
		const char *pExecutor = in_range(ClientId, 0, MAX_CLIENTS - 1) && pSelf->Server()->ClientName(ClientId)[0] ?
						pSelf->Server()->ClientName(ClientId) :
						"server console";
		str_format(aMessage, sizeof(aMessage), "World0 just finished itself thanks to %s!", pExecutor);
		for(int TargetId = 0; TargetId < MAX_CLIENTS; TargetId++)
		{
			if(TargetId != ClientId)
				SendImmediateChat(TargetId, aMessage);
		}

		if(!pSelf->RemoveWorld(0, true))
			pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to remove world");
		return;
	}

	if(WorldId == 0 && !Force)
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world 0 is the main world and cannot be removed");
	else if(!pSelf->RemoveWorld(WorldId, Force))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to remove world");
}

void CMultiWorldGameServer::ConWorldList(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	for(const auto &[WorldId, World] : pSelf->m_Worlds)
		pSelf->PrintWorld(World);
}

void CMultiWorldGameServer::ConWorldInfo(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const CWorld *pWorld = pSelf->FindWorld(pResult->GetInteger(0));
	if(pWorld)
		pSelf->PrintWorld(*pWorld);
	else
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world not found");
}

void CMultiWorldGameServer::ConWorldMovePlayer(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	pSelf->MovePlayer(pResult->GetVictim(), pResult->GetInteger(1));
}

void CMultiWorldGameServer::ConWorldSetMap(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!pSelf->SetWorldMap(pResult->GetInteger(0), pResult->GetString(1)))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to set world map");
}

void CMultiWorldGameServer::ConWorldSetMaxPlayers(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!pSelf->SetWorldMaxPlayers(pResult->GetInteger(0), pResult->GetInteger(1)))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to set world max players");
}

void CMultiWorldGameServer::ConWorldSetAllowInvite(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!pSelf->SetWorldAllowPlayerInvites(pResult->GetInteger(0), pResult->GetInteger(1) != 0))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to set world player invitation permission");
	else
		pSelf->PrintWorld(*pSelf->FindWorld(pResult->GetInteger(0)));
}

void CMultiWorldGameServer::ConWorldSetAllowJoin(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!pSelf->SetWorldAllowPlayerDirectJoin(pResult->GetInteger(0), pResult->GetInteger(1) != 0))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to set world direct join permission");
	else
		pSelf->PrintWorld(*pSelf->FindWorld(pResult->GetInteger(0)));
}

void CMultiWorldGameServer::ConWorldJoin(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!in_range(pResult->m_ClientId, 0, MAX_CLIENTS - 1))
		return;
	const int WorldId = pResult->GetInteger(0);
	const CWorld *pWorld = pSelf->FindWorld(WorldId);
	const bool FromChat = (pSelf->Console()->FlagMask() & CFGFLAG_CHAT) != 0;
	if(FromChat && pWorld && !pWorld->m_AllowPlayerDirectJoin)
	{
		pSelf->ContextForClient(pResult->m_ClientId)->SendChatTarget(pResult->m_ClientId, "Direct player joining is disabled for this world.");
		return;
	}
	pSelf->MovePlayer(pResult->m_ClientId, WorldId, true);
}

void CMultiWorldGameServer::ConWorldSpectatePlayer(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int ClientId = pResult->GetInteger(0);
	const int Delay = pResult->NumArguments() > 1 ? pResult->GetInteger(1) : 0;
	if(!pSelf->SpectatePlayer(ClientId, Delay))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to move player to spectators");
}

void CMultiWorldGameServer::ConWorldInvite(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int TargetId = pResult->GetVictim();
	const int InviterId = in_range(pResult->m_ClientId, 0, MAX_CLIENTS - 1) && pSelf->Player(pResult->m_ClientId) ? pResult->m_ClientId : -1;
	const int WorldId = pResult->NumArguments() > 1 ? pResult->GetInteger(1) : (InviterId >= 0 ? pSelf->ClientWorldId(InviterId) : 0);
	pSelf->InvitePlayer(TargetId, InviterId, WorldId, true);
}

void CMultiWorldGameServer::ConWorldInviteResponse(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int ClientId = pResult->m_ClientId;
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || !pSelf->Player(ClientId))
		return;

	CGameContext *pContext = pSelf->ContextForCommand(ClientId);
	const char *pAction = pResult->GetString(0);
	CWorldInvite Invite = pSelf->m_aWorldInvites[ClientId];
	if(Invite.m_Active && time_get() > Invite.m_ExpireTime)
	{
		pSelf->ClearWorldInvite(ClientId);
		Invite.m_Active = false;
	}

	const bool Accept = str_comp_nocase(pAction, "accept") == 0;
	const bool Decline = str_comp_nocase(pAction, "decline") == 0 || str_comp_nocase(pAction, "reject") == 0;
	if(!Accept && !Decline)
	{
		int TargetId = -1;
		if(!str_toint(pAction, &TargetId))
			TargetId = pSelf->FindClientByNameGlobal(pAction);
		pSelf->InvitePlayer(TargetId, ClientId, pSelf->ClientWorldId(ClientId), false);
		return;
	}

	if(!Invite.m_Active)
	{
		pContext->SendChatTarget(ClientId, "You do not have a pending world invitation.");
		return;
	}

	if(Decline)
	{
		pSelf->ClearWorldInvite(ClientId);
		pContext->SendChatTarget(ClientId, "World invitation declined.");
		if(pSelf->Player(Invite.m_InviterId))
		{
			char aBuf[128];
			str_format(aBuf, sizeof(aBuf), "'%s' declined your world invitation.", pSelf->Server()->ClientName(ClientId));
			pSelf->ContextForClient(Invite.m_InviterId)->SendChatTarget(Invite.m_InviterId, aBuf);
		}
		else if(Invite.m_InviterId == -1)
		{
			char aBuf[128];
			str_format(aBuf, sizeof(aBuf), "'%s' declined the server invitation to world %d.", pSelf->Server()->ClientName(ClientId), Invite.m_WorldId);
			pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
		}
		return;
	}
	const CWorld *pTargetWorld = pSelf->FindWorld(Invite.m_WorldId);
	if(!Invite.m_AdminInvite && pTargetWorld && !pTargetWorld->m_AllowPlayerInvites)
	{
		pSelf->ClearWorldInvite(ClientId);
		pContext->SendChatTarget(ClientId, "Player invitations are now disabled in that world.");
		if(pSelf->Player(Invite.m_InviterId))
			pSelf->ContextForClient(Invite.m_InviterId)->SendChatTarget(Invite.m_InviterId, "Your world invitation could not be accepted because player invitations were disabled.");
		return;
	}

	pSelf->ClearWorldInvite(ClientId);
	pContext->SendChatTarget(ClientId, "World invitation accepted; attempting to join.");
	const bool Moved = pSelf->MovePlayer(ClientId, Invite.m_WorldId);
	if(pSelf->Player(Invite.m_InviterId))
	{
		char aBuf[160];
		str_format(aBuf, sizeof(aBuf), "'%s' %s your invitation to world %d.", pSelf->Server()->ClientName(ClientId), Moved ? "accepted" : "could not accept", Invite.m_WorldId);
		pSelf->ContextForClient(Invite.m_InviterId)->SendChatTarget(Invite.m_InviterId, aBuf);
	}
	else if(Invite.m_InviterId == -1)
	{
		char aBuf[160];
		str_format(aBuf, sizeof(aBuf), "'%s' %s the server invitation to world %d.", pSelf->Server()->ClientName(ClientId), Moved ? "accepted" : "could not accept", Invite.m_WorldId);
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
	}
}

void CMultiWorldGameServer::ConWorldStats(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int ClientId = pResult->m_ClientId;
	const int WorldId = pResult->NumArguments() > 0 ?
				    pResult->GetInteger(0) :
				    (in_range(ClientId, 0, MAX_CLIENTS - 1) ? pSelf->ClientWorldId(ClientId) : 0);
	pSelf->SendPerformanceStats(ClientId, WorldId);
}

void CMultiWorldGameServer::ConGlobal(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int ClientId = pResult->m_ClientId;
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || !pSelf->Player(ClientId))
		return;

	CGameContext *pContext = pSelf->ContextForClient(ClientId);
	if(!g_Config.m_SvWorldAllowGlobalChat)
	{
		pContext->SendChatTarget(ClientId, "Global chat is disabled on this server.");
		return;
	}
	if(pContext->ProcessSpamProtection(ClientId))
		return;

	char aCensoredMessage[256];
	pContext->CensorMessage(aCensoredMessage, pResult->GetString(0), sizeof(aCensoredMessage));
	if(!aCensoredMessage[0])
		return;
	pSelf->SendGlobalPlayerChat(ClientId, aCensoredMessage);
}

void CMultiWorldGameServer::ConchainWorldDebug(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	if(pResult->NumArguments())
	{
		auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
		if(!g_Config.m_SvWorldDebug)
			pSelf->m_aExpandedWorldVoteIds.fill(-1);
		pSelf->RefreshWorldVoteMenus();
	}
}

void CMultiWorldGameServer::ConchainWorldShowSpectators(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	if(pResult->NumArguments())
		static_cast<CMultiWorldGameServer *>(pUserData)->UpdateSixupRemoteRosters();
}
