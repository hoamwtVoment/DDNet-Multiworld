/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#ifndef GAME_SERVER_HOAM_WORLD_TASKS_H
#define GAME_SERVER_HOAM_WORLD_TASKS_H

#include <engine/shared/config.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class CGameContext;
class IEngine;

/**
 * Dispatches world-specific work to the engine job pool and returns completed
 * work to the main server thread.
 *
 * Worker functions receive only copied world data. They must not capture or
 * access CGameContext, CMultiWorldGameServer, IServer or IConsole. Their
 * returned callback is invoked on the main thread after the world generation
 * has been validated.
 */
class CWorldTaskQueue
{
	class CJob;
	struct CSharedState;

public:
	struct CToken
	{
		int m_WorldId;
		std::uint64_t m_Generation;

		bool operator==(const CToken &Other) const = default;
	};

	class CContext
	{
		friend class CJob;

		CToken m_Token;
		CConfig m_Config;
		std::shared_ptr<std::atomic<bool>> m_pCancelled;

	public:
		CContext(CToken Token, const CConfig &Config, std::shared_ptr<std::atomic<bool>> pCancelled);

		int WorldId() const { return m_Token.m_WorldId; }
		std::uint64_t Generation() const { return m_Token.m_Generation; }
		const CConfig &Config() const { return m_Config; }
		bool IsCancelled() const;
	};

	using FMainThread = std::function<void(CGameContext &GameServer)>;
	using FWorker = std::function<FMainThread(const CContext &Context)>;

	struct CCompleted
	{
		CToken m_Token;
		FMainThread m_MainThread;
	};

	struct CStats
	{
		std::size_t m_Active = 0;
		std::size_t m_Ready = 0;
	};

	static constexpr std::size_t MAX_ACTIVE_TASKS = 256;
	static constexpr std::size_t MAX_ACTIVE_TASKS_PER_WORLD = 16;

	CWorldTaskQueue();
	~CWorldTaskQueue();

	CWorldTaskQueue(const CWorldTaskQueue &) = delete;
	CWorldTaskQueue &operator=(const CWorldTaskQueue &) = delete;

	bool Submit(IEngine *pEngine, CToken Token, const CConfig &Config, FWorker Worker);
	void Cancel(CToken Token);
	std::vector<CCompleted> TakeCompleted(std::size_t MaxCount);
	CStats Stats(CToken Token) const;
	void Shutdown();

private:
	std::shared_ptr<CSharedState> m_pShared;
};

#endif
