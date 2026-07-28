#ifndef GAME_SERVER_HOAM_MULTIWORLD_H
#define GAME_SERVER_HOAM_MULTIWORLD_H

#include "world_tasks.h"

#include "../gamecontext.h"

#include <engine/shared/config.h>

#include <array>
#include <bitset>
#include <map>
#include <memory>
#include <string>
#include <vector>

class CMultiWorldGameServer final : public IGameServer
{
	friend class CGameContext;

	struct CPerformanceSamples
	{
		static constexpr size_t MAX_SAMPLES = 512;
		std::array<int64_t, MAX_SAMPLES> m_aValues{};
		size_t m_Count = 0;
		size_t m_Next = 0;

		void Add(int64_t Value);
		int64_t Latest() const;
		double Average() const;
		int64_t Percentile(double Percent) const;
		int64_t Maximum() const;
	};

	struct CWorld
	{
		int m_Id = 0;
		int m_MaxPlayers = MAX_CLIENTS;
		std::string m_MapName;
		std::string m_RedirectName;
		std::unique_ptr<CGameContext> m_pGame;
		CConfig m_Config;
		std::uint64_t m_TaskGeneration = 0;
		bool m_Initialized = false;
		bool m_Sleeping = false;
		bool m_IsRedirect = false;
		int m_RedirectPort = 0;
		bool m_AllowPlayerInvites = true;
		bool m_AllowPlayerDirectJoin = true;
		CPerformanceSamples m_TickTimes;
		CPerformanceSamples m_SnapTimes;
		CPerformanceSamples m_ConfigSwitchTimes;
	};

	struct CReconnectState
	{
		int m_WorldId = 0;
		int64_t m_DisconnectTime = 0;
	};

	struct CWorldInvite
	{
		bool m_Active = false;
		int m_InviterId = -1;
		int m_WorldId = 0;
		int64_t m_ExpireTime = 0;
		bool m_AdminInvite = false;
	};

	struct CAntibotWorldLayout
	{
		int m_WorldId = 0;
		const IMap *m_pMap = nullptr;
		int m_MapWidth = 0;
		int m_MapHeight = 0;
		int m_ReservedWidth = 0;
		int m_ReservedHeight = 0;
		int m_OffsetY = 0;
	};

	enum class EReconnectFeedback
	{
		NONE,
		RESTORED,
		EXPIRED,
		UNAVAILABLE,
	};

	IServer *m_pServer = nullptr;
	IConfigManager *m_pConfigManager = nullptr;
	IConsole *m_pConsole = nullptr;
	IEngine *m_pEngine = nullptr;
	IStorage *m_pStorage = nullptr;
	IAntibot *m_pAntibot = nullptr;

	std::map<int, CWorld> m_Worlds;
	CWorldTaskQueue m_WorldTasks;
	std::map<std::string, CReconnectState> m_ReconnectStates;
	std::map<int, std::string> m_PendingMapChanges;
	std::map<int, bool> m_PendingWorldRemovals;
	std::shared_ptr<IMap> m_pPreviousMainMap;
	std::vector<int> m_vActiveWorldIds;
	std::array<int, MAX_CLIENTS> m_aClientWorldIds{};
	std::array<bool, MAX_CLIENTS> m_aChangingWorlds{};
	std::array<EReconnectFeedback, MAX_CLIENTS> m_aReconnectFeedback{};
	std::array<int, MAX_CLIENTS> m_aReconnectFeedbackWorld{};
	std::array<CWorldInvite, MAX_CLIENTS> m_aWorldInvites{};
	std::array<std::bitset<MAX_CLIENTS>, MAX_CLIENTS> m_aSixupRemoteKnown{};
	std::array<int, MAX_CLIENTS> m_aExpandedWorldVoteIds{};
	std::vector<CAntibotWorldLayout> m_vAntibotWorldLayouts;
	int m_AntibotNextMapY = 0;
	std::uint64_t m_NextWorldTaskGeneration = 1;
	bool m_Initialized = false;
	bool m_MainWorldOnlyReload = false;
	static thread_local const CMultiWorldGameServer *ms_pActiveMultiWorld;
	static thread_local int ms_ActiveWorldId;

	class CActiveWorldScope
	{
		CMultiWorldGameServer *m_pMultiWorld;
		const CMultiWorldGameServer *m_pPreviousActiveMultiWorld;
		CConfig *m_pPreviousConfig;
		int m_PreviousWorldId;
		int m_WorldId;

	public:
		CActiveWorldScope(CMultiWorldGameServer *pMultiWorld, int WorldId);
		~CActiveWorldScope();
	};

	CWorld *FindWorld(int WorldId);
	const CWorld *FindWorld(int WorldId) const;
	CGameContext *Context(int WorldId);
	const CGameContext *Context(int WorldId) const;
	CGameContext *ContextForClient(int ClientId);
	const CGameContext *ContextForClient(int ClientId) const;
	bool InitializeWorld(CWorld &World);
	void ShutdownWorld(CWorld &World);
	void BeginWorldTaskGeneration(CWorld &World);
	void InvalidateWorldTasks(CWorld &World);
	void ProcessCompletedWorldTasks();
	int NextWorldId() const;
	bool AddWorld(int WorldId, const char *pMapName, int MaxPlayers);
	bool AddRedirectWorld(int Port, int WorldId, const char *pDisplayName);
	bool RemoveWorld(int WorldId, bool Force = false);
	bool SetWorldMap(int WorldId, const char *pMapName);
	bool SetWorldMaxPlayers(int WorldId, int MaxPlayers);
	bool SetWorldAllowPlayerInvites(int WorldId, bool Allow);
	bool SetWorldAllowPlayerDirectJoin(int WorldId, bool Allow);
	void PrintWorld(const CWorld &World) const;
	std::string ReconnectKey(int ClientId) const;
	void RecordReconnectState(int ClientId);
	void ExpireReconnectStates();
	void SendReconnectFeedback(int ClientId);
	void RecordConfigSwitch(int WorldId, int64_t Nanoseconds);
	void SendPerformanceStats(int ClientId, int WorldId);
	void RefreshWorldVoteMenus();
	void SendRemotePlayerInfos(int SnappingClient);
	void SendSixupRemoteClientInfo(int ViewerId, int TargetId);
	void RemoveSixupRemotePlayer(int TargetId);
	void UpdateSixupRemoteRosters();
	void ExpireWorldInvites();
	void ClearWorldInvite(int ClientId);
	bool InvitePlayer(int TargetId, int InviterId, int WorldId, bool AdminInvite);
	void SendGlobalChat(const char *pText, int VersionFlags = CGameContext::FLAG_SIX | CGameContext::FLAG_SIXUP);
	void SendGlobalPlayerChat(int ClientId, const char *pText);
	bool AnyVoteActive() const;

	static void ConWorldAdd(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldAddRedirect(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldRemove(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldList(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldInfo(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldMovePlayer(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldSetMap(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldSetMaxPlayers(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldSetAllowInvite(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldSetAllowJoin(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldJoin(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldSpectatePlayer(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldInvite(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldInviteResponse(IConsole::IResult *pResult, void *pUserData);
	static void ConWorldStats(IConsole::IResult *pResult, void *pUserData);
	static void ConGlobal(IConsole::IResult *pResult, void *pUserData);
	static void ConchainWorldDebug(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData);
	static void ConchainWorldShowSpectators(IConsole::IResult *pResult, void *pUserData, IConsole::FCommandCallback pfnCallback, void *pCallbackUserData);

public:
	CMultiWorldGameServer();
	~CMultiWorldGameServer() override;

	IServer *Server() const { return m_pServer; }
	IConsole *Console() const { return m_pConsole; }
	CGameContext *ContextForCommand(int ClientId);
	const CGameContext *ContextForCommand(int ClientId) const;
	bool MovePlayer(int ClientId, int WorldId, bool FromMenu = false);
	bool ClientChangingWorld(int ClientId) const;
	void RequestWorldMapChange(int WorldId, const char *pMapName);
	bool SameWorld(int ClientId1, int ClientId2) const;
	int FindClientByNameGlobal(const char *pName) const;
	CPlayer *Player(int ClientId);
	const CPlayer *Player(int ClientId) const;
	bool TryResumeTimedOutPlayer(int ClientId, const char *pTimeoutCode);
	int WorldPlayerCount(int WorldId) const;
	int WorldVoteOptionCount(int ClientId) const;
	bool FormatWorldVoteDescription(int ClientId, int Index, char *pBuffer, int BufferSize) const;
	bool HandleWorldVoteOption(int ClientId, const char *pDescription);
	void ResetClientVoteMenu(int ClientId);
	void RefreshSixupRemoteClientInfo(int ClientId);
	bool GlobalVoteActive() const;
	void CallGlobalManagementVote(const CNetMsg_Cl_CallVote *pMsg, int ClientId);
	void CastGlobalVote(const CNetMsg_Cl_Vote *pMsg, int ClientId);
	void OnGlobalVoteClientDrop(int ClientId);
	bool SpectatePlayer(int ClientId, int DelayMinutes);
	bool QueueWorldTask(int WorldId, CWorldTaskQueue::FWorker Worker);

	void OnInit(const void *pPersistentData) override;
	void OnConsoleInit() override;
	[[nodiscard]] bool OnMapChange(char *pNewMapName, int MapNameSize) override;
	void OnMapLoadResult(bool Success) override;
	void OnShutdown(void *pPersistentData) override;
	void OnTick() override;
	void OnSnap(int ClientId, bool GlobalSnap, bool RecordingDemo) override;
	void OnPostGlobalSnap() override;
	void OnMessage(int MsgId, CUnpacker *pUnpacker, int ClientId) override;
	bool OnClientDataPersist(int ClientId, void *pData) override;
	void OnClientConnected(int ClientId, void *pPersistentData) override;
	void OnClientEnter(int ClientId) override;
	void OnClientMapReloaded(int ClientId) override;
	void OnClientDrop(int ClientId, const char *pReason) override;
	void OnClientPrepareInput(int ClientId, void *pInput) override;
	void OnClientDirectInput(int ClientId, const void *pInput) override;
	void OnClientPredictedInput(int ClientId, const void *pInput) override;
	void OnClientPredictedEarlyInput(int ClientId, const void *pInput) override;
	void PreInputClients(int ClientId, bool *pClients) override;
	bool IsClientReady(int ClientId) const override;
	bool IsClientPlayer(int ClientId) const override;
	bool IsClientHighBandwidth(int ClientId) const override;
	int PersistentDataSize() const override;
	int PersistentClientDataSize() const override;
	CUuid GameUuid() const override;
	const char *GameType() const override;
	const char *Version() const override;
	const char *NetVersion() const override;
	IMap *Map() override;
	const IMap *Map() const override;
	IMap *MapForClient(int ClientId) override;
	const IMap *MapForClient(int ClientId) const override;
	int ClientWorldId(int ClientId) const override;
	int SelectWorldForClient(int ClientId) override;
	int ActiveWorldId() const override { return ms_pActiveMultiWorld == this ? ms_ActiveWorldId : -1; }
	CNetObjHandler *GetNetObjHandler() override;
	protocol7::CNetObjHandler *GetNetObjHandler7() override;
	void OnPreTickTeehistorian() override;
	void OnSetAuthed(int ClientId, int Level) override;
	bool PlayerExists(int ClientId) const override;
	void TeehistorianRecordAntibot(const void *pData, int DataSize) override;
	void TeehistorianRecordPlayerJoin(int ClientId, bool Sixup) override;
	void TeehistorianRecordPlayerDrop(int ClientId, const char *pReason) override;
	void TeehistorianRecordPlayerRejoin(int ClientId) override;
	void TeehistorianRecordPlayerName(int ClientId, const char *pName) override;
	void TeehistorianRecordPlayerFinish(int ClientId, int TimeTicks) override;
	void TeehistorianRecordTeamFinish(int TeamId, int TimeTicks) override;
	void TeehistorianRecordAuthLogin(int ClientId, int Level, const char *pAuthName) override;
	void FillAntibot(CAntibotRoundData *pData) override;
	void OnUpdatePlayerServerInfo(CJsonWriter *pJsonWriter, int ClientId) override;
};

#endif
