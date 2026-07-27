#include "multiworld.h"

#include <base/log.h>
#include <base/mem.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/console.h>
#include <engine/engine.h>
#include <engine/server/server.h>
#include <engine/shared/config.h>
#include <engine/storage.h>

#include "../gamecontroller.h"
#include "../player.h"

#include <algorithm>

namespace
{
void CopyGameConfig(CConfig &Destination, const CConfig &Source)
{
#define MACRO_CONFIG_INT(Name, ScriptName, Def, Min, Max, Flags, Desc) \
	if((Flags) & CFGFLAG_GAME) \
		Destination.m_##Name = Source.m_##Name;
#define MACRO_CONFIG_COL(Name, ScriptName, Def, Flags, Desc) \
	if((Flags) & CFGFLAG_GAME) \
		Destination.m_##Name = Source.m_##Name;
#define MACRO_CONFIG_STR(Name, ScriptName, Len, Def, Flags, Desc) \
	if((Flags) & CFGFLAG_GAME) \
		str_copy(Destination.m_##Name, Source.m_##Name, Len);
#include <engine/shared/config_variables.h>
#undef MACRO_CONFIG_INT
#undef MACRO_CONFIG_COL
#undef MACRO_CONFIG_STR
}
}

CMultiWorldGameServer::CActiveWorldScope::CActiveWorldScope(CMultiWorldGameServer *pMultiWorld, int WorldId) :
	m_pMultiWorld(pMultiWorld),
	m_PreviousWorldId(pMultiWorld->m_ActiveWorldId)
{
	CWorld *pPreviousWorld = m_pMultiWorld->FindWorld(m_PreviousWorldId >= 0 ? m_PreviousWorldId : 0);
	if(pPreviousWorld)
		CopyGameConfig(pPreviousWorld->m_Config, g_Config);

	CWorld *pWorld = m_pMultiWorld->FindWorld(WorldId);
	if(pWorld)
		CopyGameConfig(g_Config, pWorld->m_Config);
	m_pMultiWorld->m_ActiveWorldId = WorldId;
}

CMultiWorldGameServer::CActiveWorldScope::~CActiveWorldScope()
{
	CWorld *pWorld = m_pMultiWorld->FindWorld(m_pMultiWorld->m_ActiveWorldId);
	if(pWorld)
		CopyGameConfig(pWorld->m_Config, g_Config);

	CWorld *pPreviousWorld = m_pMultiWorld->FindWorld(m_PreviousWorldId >= 0 ? m_PreviousWorldId : 0);
	if(pPreviousWorld)
		CopyGameConfig(g_Config, pPreviousWorld->m_Config);
	m_pMultiWorld->m_ActiveWorldId = m_PreviousWorldId;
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
	m_aReconnectFeedback.fill(EReconnectFeedback::NONE);
	m_aReconnectFeedbackWorld.fill(0);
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
	if(m_ActiveWorldId >= 0)
	{
		CGameContext *pActive = Context(m_ActiveWorldId);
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
	if(World.m_Id == 0)
	{
		World.m_MapName = World.m_pGame->Map()->FullName();
		World.m_Initialized = true;
		return true;
	}

	World.m_pGame->SetMultiWorldContext(this, World.m_Id, false, m_pServer, m_pConfigManager, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	if(World.m_pGame->Map()->IsLoaded())
		World.m_pGame->Map()->Unload();
	if(!World.m_pGame->LoadWorldMap(World.m_MapName.c_str()))
	{
		char aBuf[256];
		str_format(aBuf, sizeof(aBuf), "failed to load map '%s' for world %d", World.m_MapName.c_str(), World.m_Id);
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
		return false;
	}
	if(!static_cast<CServer *>(m_pServer)->RegisterWorldMap(World.m_Id, World.m_pGame->Map()))
	{
		return false;
	}

	CActiveWorldScope Scope(this, World.m_Id);
	World.m_pGame->OnInit(nullptr);
	World.m_Initialized = true;
	return true;
}

void CMultiWorldGameServer::ShutdownWorld(CWorld &World)
{
	if(!World.m_Initialized)
		return;
	CActiveWorldScope Scope(this, World.m_Id);
	World.m_pGame->OnShutdown(nullptr);
	World.m_Initialized = false;
	if(World.m_Id != 0)
		static_cast<CServer *>(m_pServer)->UnregisterWorldMap(World.m_Id);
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
	World.m_Config = g_Config;
	if(m_pServer)
		World.m_pGame->SetMultiWorldContext(this, WorldId, false, m_pServer, m_pConfigManager, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);

	auto [It, Inserted] = m_Worlds.emplace(WorldId, std::move(World));
	if(!Inserted)
		return false;
	if(m_Initialized && !InitializeWorld(It->second))
	{
		m_Worlds.erase(It);
		return false;
	}
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::RemoveWorld(int WorldId)
{
	if(WorldId == 0)
		return false;
	if(GlobalVoteActive())
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "cannot remove a world while a global vote is active");
		return false;
	}
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld)
		return false;
	if(m_ActiveWorldId >= 0)
	{
		m_PendingWorldRemovals.insert(WorldId);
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
	RefreshWorldVoteMenus();
	return true;
}

bool CMultiWorldGameServer::SetWorldMap(int WorldId, const char *pMapName)
{
	CWorld *pWorld = FindWorld(WorldId);
	if(!pWorld || WorldId == 0 || !pMapName[0])
		return false;
	if(GlobalVoteActive())
	{
		Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "cannot change a world map while a global vote is active");
		return false;
	}
	if(m_ActiveWorldId >= 0)
	{
		m_PendingMapChanges[WorldId] = pMapName;
		return true;
	}

	for(int ClientId = 0; ClientId < MAX_CLIENTS; ClientId++)
	{
		if(m_aClientWorldIds[ClientId] == WorldId && !Server()->ClientSlotEmpty(ClientId))
		{
			if(!MovePlayer(ClientId, 0))
			{
				Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to move every player to world 0; map was not changed");
				return false;
			}
		}
	}
	ShutdownWorld(*pWorld);
	pWorld->m_MapName = pMapName;
	pWorld->m_pGame = std::make_unique<CGameContext>();
	pWorld->m_Config = g_Config;
	pWorld->m_pGame->SetMultiWorldContext(this, WorldId, false, m_pServer, m_pConfigManager, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	if(m_Initialized && !InitializeWorld(*pWorld))
		return false;
	RefreshWorldVoteMenus();
	return true;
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

void CMultiWorldGameServer::PrintWorld(const CWorld &World) const
{
	char aBuf[512];
	str_format(aBuf, sizeof(aBuf), "id=%d map='%s' players=%d/%d initialized=%d", World.m_Id, World.m_MapName.c_str(), WorldPlayerCount(World.m_Id), World.m_MaxPlayers, World.m_Initialized);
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
	if(!pTarget || !pTarget->m_Initialized)
	{
		ContextForClient(ClientId)->SendChatTarget(ClientId, "World is unavailable.");
		return false;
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
	if(pOldContext && pOldContext->PlayerExists(ClientId))
	{
		CActiveWorldScope Scope(this, OldWorldId);
		pOldContext->OnClientDrop(ClientId, "changing world");
		pOldContext->m_World.RemoveEntitiesFromPlayer(ClientId);
	}

	m_aClientWorldIds[ClientId] = WorldId;
	m_aReconnectFeedback[ClientId] = EReconnectFeedback::NONE;
	static_cast<CServer *>(m_pServer)->SetClientWorldId(ClientId, WorldId);
	static_cast<CServer *>(m_pServer)->RejoinClientWorld(ClientId);
	if(Server()->ClientSlotEmpty(ClientId))
		return false;

	char aBuf[256];
	str_format(aBuf, sizeof(aBuf), "moving client %d from world %d to world %d%s", ClientId, OldWorldId, WorldId, FromMenu ? " via vote menu" : "");
	Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aBuf);
	RefreshWorldVoteMenus();
	return true;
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

bool CMultiWorldGameServer::FormatWorldVoteDescription(int Index, char *pBuffer, int BufferSize) const
{
	if(Index < 0 || Index >= (int)m_Worlds.size())
		return false;
	auto It = m_Worlds.begin();
	std::advance(It, Index);
	const CWorld &World = It->second;
	str_format(pBuffer, BufferSize, "[WORLD %d] %s %d/%d", World.m_Id, World.m_MapName.c_str(), WorldPlayerCount(World.m_Id), World.m_MaxPlayers);

	int Shown = 0;
	for(int ClientId = 0; ClientId < MAX_CLIENTS && Shown < 3; ClientId++)
	{
		if(m_aClientWorldIds[ClientId] != World.m_Id || Server()->ClientSlotEmpty(ClientId) || !Server()->ClientName(ClientId)[0])
			continue;
		str_append(pBuffer, Shown == 0 ? " | " : ",", BufferSize);
		str_append(pBuffer, Server()->ClientName(ClientId), BufferSize);
		Shown++;
	}
	return true;
}

bool CMultiWorldGameServer::ParseWorldVoteDescription(const char *pDescription, int *pWorldId) const
{
	if(!pDescription || !pWorldId || !str_startswith(pDescription, "[WORLD "))
		return false;
	const char *pId = pDescription + str_length("[WORLD ");
	const char *pEnd = str_find(pId, "]");
	if(!pEnd || pEnd == pId || pEnd[1] != ' ')
		return false;

	const int IdLength = (int)(pEnd - pId);
	char aId[16];
	if(IdLength <= 0 || IdLength >= (int)sizeof(aId))
		return false;
	mem_copy(aId, pId, IdLength);
	aId[IdLength] = '\0';

	int WorldId = 0;
	if(!str_toint(aId, &WorldId) || WorldId < 0)
		return false;
	*pWorldId = WorldId;
	return true;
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
		if(WorldId == SnappingWorld || !World.m_Initialized)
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
	pMain->SetMultiWorldContext(this, 0, true, m_pServer, m_pConfigManager, m_pConsole, m_pEngine, m_pStorage, m_pAntibot);
	pMain->OnConsoleInit();

	Console()->Register("world_add", "i[world id] ?s[map] ?i[max players]", CFGFLAG_SERVER, ConWorldAdd, this, "Create an isolated world; omitted map uses the main map");
	Console()->Register("world_remove", "i[world id]", CFGFLAG_SERVER, ConWorldRemove, this, "Remove a world and move its players to world 0");
	Console()->Register("world_list", "", CFGFLAG_SERVER, ConWorldList, this, "List all worlds");
	Console()->Register("world_info", "i[world id]", CFGFLAG_SERVER, ConWorldInfo, this, "Show world details");
	Console()->Register("world_moveplayer", "v[id] i[world id]", CFGFLAG_SERVER, ConWorldMovePlayer, this, "Move a player to a world");
	Console()->Register("world_setmap", "i[world id] r[map]", CFGFLAG_SERVER, ConWorldSetMap, this, "Change a non-main world's map");
	Console()->Register("world_setmaxplayers", "i[world id] i[max players]", CFGFLAG_SERVER, ConWorldSetMaxPlayers, this, "Set a world's player limit");
	Console()->Register("world_join", "i[world id]", CFGFLAG_CHAT | CFGFLAG_SERVER, ConWorldJoin, this, "Join a multi-world world");
	Console()->Register("world_spectateplayer", "i[client id] ?i[delay minutes]", CFGFLAG_SERVER, ConWorldSpectatePlayer, this, "Move a player in any world to spectators");
	Console()->Register("world_invite", "v[id] ?i[world id]", CFGFLAG_SERVER, ConWorldInvite, this, "Invite a player to a world");
	Console()->Register("worldinvite", "s[action]", CFGFLAG_CHAT, ConWorldInviteResponse, this, "Accept or decline a pending world invitation");
	Console()->Chain("sv_world_vote_menu", ConchainWorldVoteMenu, this);
}

void CMultiWorldGameServer::OnInit(const void *pPersistentData)
{
	CWorld &Main = m_Worlds.at(0);
	{
		CActiveWorldScope Scope(this, 0);
		Main.m_pGame->OnInit(pPersistentData);
	}
	Main.m_MapName = Main.m_pGame->Map()->FullName();
	Main.m_MaxPlayers = Server()->MaxClients();
	Main.m_Initialized = true;
	m_Initialized = true;

	for(auto &[WorldId, World] : m_Worlds)
	{
		if(WorldId != 0)
			InitializeWorld(World);
	}

	// The engine sends its first MAP_CHANGE before OnInit during a main-map
	// reload. Child worlds have just been rebuilt here, so pin every child
	// client to the newly registered map generation and resend the handshake.
	// If a child failed to initialize, safely route its clients to world 0.
	if(pPersistentData)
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
}

bool CMultiWorldGameServer::OnMapChange(char *pNewMapName, int MapNameSize)
{
	return Context(0)->OnMapChange(pNewMapName, MapNameSize);
}

void CMultiWorldGameServer::OnShutdown(void *pPersistentData)
{
	for(auto &Known : m_aSixupRemoteKnown)
		Known.reset();
	for(auto It = m_Worlds.rbegin(); It != m_Worlds.rend(); ++It)
	{
		if(It->first == 0 || !It->second.m_Initialized)
			continue;
		ShutdownWorld(It->second);
	}
	CWorld &Main = m_Worlds.at(0);
	if(Main.m_Initialized)
	{
		CActiveWorldScope Scope(this, 0);
		Main.m_pGame->OnShutdown(pPersistentData);
		Main.m_Initialized = false;
	}
	m_Initialized = false;
}

void CMultiWorldGameServer::OnTick()
{
	ExpireWorldInvites();
	ExpireReconnectStates();
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_Initialized)
			continue;
		CActiveWorldScope Scope(this, WorldId);
		World.m_pGame->OnTick();
	}

	const auto PendingWorldRemovals = std::move(m_PendingWorldRemovals);
	m_PendingWorldRemovals.clear();
	const auto PendingMapChanges = std::move(m_PendingMapChanges);
	m_PendingMapChanges.clear();
	for(const int WorldId : PendingWorldRemovals)
		RemoveWorld(WorldId);
	for(const auto &[WorldId, MapName] : PendingMapChanges)
	{
		if(!PendingWorldRemovals.contains(WorldId))
			SetWorldMap(WorldId, MapName.c_str());
	}

	UpdateSixupRemoteRosters();
}

void CMultiWorldGameServer::OnSnap(int ClientId, bool GlobalSnap, bool RecordingDemo)
{
	if(ClientId < 0)
	{
		CActiveWorldScope Scope(this, 0);
		Context(0)->OnSnap(ClientId, GlobalSnap, RecordingDemo);
		return;
	}
	CGameContext *pContext = ContextForClient(ClientId);
	CActiveWorldScope Scope(this, pContext->WorldId());
	pContext->OnSnap(ClientId, GlobalSnap, RecordingDemo);
	SendRemotePlayerInfos(ClientId);
}

void CMultiWorldGameServer::OnPostGlobalSnap()
{
	for(auto &[WorldId, World] : m_Worlds)
	{
		if(!World.m_Initialized)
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
	CGameContext *pContext = ContextForClient(ClientId);
	CActiveWorldScope Scope(this, pContext->WorldId());
	pContext->OnClientConnected(ClientId, pPersistentData);
}

void CMultiWorldGameServer::OnClientEnter(int ClientId)
{
	CGameContext *pContext = ContextForClient(ClientId);
	{
		CActiveWorldScope Scope(this, pContext->WorldId());
		pContext->OnClientEnter(ClientId);
	}
	if(GlobalVoteActive() && pContext != Context(0))
	{
		Context(0)->SendVoteSet(ClientId);
		Context(0)->m_VoteUpdate = true;
	}
	SendReconnectFeedback(ClientId);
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
		if(!World.m_Initialized)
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
void CMultiWorldGameServer::FillAntibot(CAntibotRoundData *pData) { Context(0)->FillAntibot(pData); }
void CMultiWorldGameServer::OnUpdatePlayerServerInfo(CJsonWriter *pJsonWriter, int ClientId) { ContextForClient(ClientId)->OnUpdatePlayerServerInfo(pJsonWriter, ClientId); }

void CMultiWorldGameServer::ConWorldAdd(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int WorldId = pResult->GetInteger(0);
	const char *pMap = pResult->NumArguments() > 1 ? pResult->GetString(1) : "";
	const int MaxPlayers = pResult->NumArguments() > 2 ? pResult->GetInteger(2) : g_Config.m_SvMaxClients;
	if(!pSelf->AddWorld(WorldId, pMap, MaxPlayers))
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "failed to add world");
}

void CMultiWorldGameServer::ConWorldRemove(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!pSelf->RemoveWorld(pResult->GetInteger(0)))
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

void CMultiWorldGameServer::ConWorldJoin(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	if(!in_range(pResult->m_ClientId, 0, MAX_CLIENTS - 1))
		return;
	pSelf->MovePlayer(pResult->m_ClientId, pResult->GetInteger(0), true);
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

	CGameContext *pInviterContext = pSelf->ContextForCommand(InviterId);
	if(!pSelf->Player(TargetId))
	{
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "invalid world invitation target");
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "Invalid player to invite.");
		return;
	}
	if(TargetId == InviterId)
	{
		pInviterContext->SendChatTarget(InviterId, "You cannot invite yourself.");
		return;
	}
	const CWorld *pWorld = pSelf->FindWorld(WorldId);
	if(!pWorld || !pWorld->m_Initialized)
	{
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world invitation target world is unavailable");
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That world is unavailable.");
		return;
	}
	if(pSelf->WorldPlayerCount(WorldId) >= pWorld->m_MaxPlayers)
	{
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That world is full.");
		else
			pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "world invitation target world is full");
		return;
	}
	if(pSelf->ClientWorldId(TargetId) == WorldId)
	{
		if(InviterId >= 0)
			pInviterContext->SendChatTarget(InviterId, "That player is already in the requested world.");
		else
			pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", "player is already in the requested world");
		return;
	}

	const CWorldInvite PreviousInvite = pSelf->m_aWorldInvites[TargetId];
	if(PreviousInvite.m_Active && pSelf->Player(PreviousInvite.m_InviterId))
		pSelf->ContextForClient(PreviousInvite.m_InviterId)->SendChatTarget(PreviousInvite.m_InviterId, "Your previous world invitation was replaced.");

	CWorldInvite &Invite = pSelf->m_aWorldInvites[TargetId];
	Invite.m_Active = true;
	Invite.m_InviterId = InviterId;
	Invite.m_WorldId = WorldId;
	Invite.m_ExpireTime = time_get() + time_freq() * 60;

	char aTargetMessage[256];
	if(InviterId >= 0)
		str_format(aTargetMessage, sizeof(aTargetMessage), "'%s' invited you to world %d. Use /worldinvite accept or /worldinvite decline within 60 seconds.", pSelf->Server()->ClientName(InviterId), WorldId);
	else
		str_format(aTargetMessage, sizeof(aTargetMessage), "The server invited you to world %d. Use /worldinvite accept or /worldinvite decline within 60 seconds.", WorldId);
	pSelf->ContextForClient(TargetId)->SendChatTarget(TargetId, aTargetMessage);

	char aFeedback[160];
	str_format(aFeedback, sizeof(aFeedback), "Invited '%s' to world %d.", pSelf->Server()->ClientName(TargetId), WorldId);
	if(InviterId >= 0)
		pInviterContext->SendChatTarget(InviterId, aFeedback);
	else
		pSelf->Console()->Print(IConsole::OUTPUT_LEVEL_STANDARD, "world", aFeedback);
}

void CMultiWorldGameServer::ConWorldInviteResponse(IConsole::IResult *pResult, void *pUserData)
{
	auto *pSelf = static_cast<CMultiWorldGameServer *>(pUserData);
	const int ClientId = pResult->m_ClientId;
	if(!in_range(ClientId, 0, MAX_CLIENTS - 1) || !pSelf->Player(ClientId))
		return;

	CGameContext *pContext = pSelf->ContextForCommand(ClientId);
	CWorldInvite Invite = pSelf->m_aWorldInvites[ClientId];
	if(Invite.m_Active && time_get() > Invite.m_ExpireTime)
	{
		pSelf->ClearWorldInvite(ClientId);
		Invite.m_Active = false;
	}
	if(!Invite.m_Active)
	{
		pContext->SendChatTarget(ClientId, "You do not have a pending world invitation.");
		return;
	}

	const char *pAction = pResult->GetString(0);
	if(str_comp_nocase(pAction, "decline") == 0)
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
	if(str_comp_nocase(pAction, "accept") != 0)
	{
		pContext->SendChatTarget(ClientId, "Usage: /worldinvite accept or /worldinvite decline");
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

void CMultiWorldGameServer::ConchainWorldVoteMenu(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData)
{
	pfnCallback(pResult, pCallbackUserData);
	if(pResult->NumArguments())
		static_cast<CMultiWorldGameServer *>(pUserData)->RefreshWorldVoteMenus();
}
