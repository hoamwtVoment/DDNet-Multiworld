/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */
#include "world_tasks.h"

#include <base/lock.h>

#include <engine/engine.h>
#include <engine/shared/jobs.h>

#include <algorithm>
#include <deque>
#include <utility>

struct CWorldTaskQueue::CSharedState
{
	CLock m_Lock;
	bool m_Accepting GUARDED_BY(m_Lock) = true;
	std::deque<CCompleted> m_Completed GUARDED_BY(m_Lock);
	std::vector<std::weak_ptr<CJob>> m_vJobs GUARDED_BY(m_Lock);
};

class CWorldTaskQueue::CJob final : public IJob
{
	CToken m_Token;
	CContext m_Context;
	FWorker m_Worker;
	std::shared_ptr<CSharedState> m_pShared;

	void Run() override
	{
		if(m_Context.IsCancelled())
			return;

		FMainThread MainThread;
		{
			CGameConfigScope ConfigScope(&m_Context.m_Config);
			MainThread = m_Worker(m_Context);
		}
		if(m_Context.IsCancelled() || !MainThread)
			return;

		const CLockScope LockScope(m_pShared->m_Lock);
		if(m_pShared->m_Accepting && !m_Context.IsCancelled())
			m_pShared->m_Completed.push_back({m_Token, std::move(MainThread)});
	}

public:
	CJob(CToken Token, const CConfig &Config, FWorker Worker, std::shared_ptr<CSharedState> pShared) :
		m_Token(Token),
		m_Context(Token, Config, std::make_shared<std::atomic<bool>>(false)),
		m_Worker(std::move(Worker)),
		m_pShared(std::move(pShared))
	{
		Abortable(true);
	}

	CToken Token() const { return m_Token; }

	bool Abort() override
	{
		m_Context.m_pCancelled->store(true, std::memory_order_release);
		return IJob::Abort();
	}
};

CWorldTaskQueue::CContext::CContext(CToken Token, const CConfig &Config, std::shared_ptr<std::atomic<bool>> pCancelled) :
	m_Token(Token),
	m_Config(Config),
	m_pCancelled(std::move(pCancelled))
{
}

bool CWorldTaskQueue::CContext::IsCancelled() const
{
	return m_pCancelled->load(std::memory_order_acquire);
}

CWorldTaskQueue::CWorldTaskQueue() :
	m_pShared(std::make_shared<CSharedState>())
{
}

CWorldTaskQueue::~CWorldTaskQueue()
{
	Shutdown();
}

bool CWorldTaskQueue::Submit(IEngine *pEngine, CToken Token, const CConfig &Config, FWorker Worker)
{
	if(!pEngine || !Worker)
		return false;

	auto pJob = std::make_shared<CJob>(Token, Config, std::move(Worker), m_pShared);
	{
		const CLockScope LockScope(m_pShared->m_Lock);
		if(!m_pShared->m_Accepting)
			return false;

		std::size_t ActiveTasks = m_pShared->m_Completed.size();
		std::size_t ActiveWorldTasks = std::count_if(m_pShared->m_Completed.begin(), m_pShared->m_Completed.end(), [&](const CCompleted &Completed) {
			return Completed.m_Token.m_WorldId == Token.m_WorldId;
		});
		std::erase_if(m_pShared->m_vJobs, [&](const std::weak_ptr<CJob> &pWeakJob) {
			const std::shared_ptr<CJob> pExistingJob = pWeakJob.lock();
			if(!pExistingJob)
				return true;
			ActiveTasks++;
			if(pExistingJob->Token().m_WorldId == Token.m_WorldId)
				ActiveWorldTasks++;
			return false;
		});
		if(ActiveTasks >= MAX_ACTIVE_TASKS || ActiveWorldTasks >= MAX_ACTIVE_TASKS_PER_WORLD)
			return false;
		m_pShared->m_vJobs.emplace_back(pJob);
	}
	pEngine->AddJob(std::move(pJob));
	return true;
}

void CWorldTaskQueue::Cancel(CToken Token)
{
	const CLockScope LockScope(m_pShared->m_Lock);
	std::erase_if(m_pShared->m_Completed, [&](const CCompleted &Completed) {
		return Completed.m_Token == Token;
	});
	std::erase_if(m_pShared->m_vJobs, [&](const std::weak_ptr<CJob> &pWeakJob) {
		const std::shared_ptr<CJob> pJob = pWeakJob.lock();
		if(!pJob)
			return true;
		if(pJob->Token() == Token)
			pJob->Abort();
		return false;
	});
}

std::vector<CWorldTaskQueue::CCompleted> CWorldTaskQueue::TakeCompleted(std::size_t MaxCount)
{
	std::vector<CCompleted> vCompleted;
	const CLockScope LockScope(m_pShared->m_Lock);
	const std::size_t Count = std::min(MaxCount, m_pShared->m_Completed.size());
	vCompleted.reserve(Count);
	for(std::size_t i = 0; i < Count; i++)
	{
		vCompleted.push_back(std::move(m_pShared->m_Completed.front()));
		m_pShared->m_Completed.pop_front();
	}
	return vCompleted;
}

CWorldTaskQueue::CStats CWorldTaskQueue::Stats(CToken Token) const
{
	CStats Result;
	const CLockScope LockScope(m_pShared->m_Lock);
	for(const std::weak_ptr<CJob> &pWeakJob : m_pShared->m_vJobs)
	{
		const std::shared_ptr<CJob> pJob = pWeakJob.lock();
		if(pJob && pJob->Token() == Token)
			Result.m_Active++;
	}
	for(const CCompleted &Completed : m_pShared->m_Completed)
	{
		if(Completed.m_Token == Token)
			Result.m_Ready++;
	}
	return Result;
}

void CWorldTaskQueue::Shutdown()
{
	const CLockScope LockScope(m_pShared->m_Lock);
	if(!m_pShared->m_Accepting)
		return;
	m_pShared->m_Accepting = false;
	m_pShared->m_Completed.clear();
	for(const std::weak_ptr<CJob> &pWeakJob : m_pShared->m_vJobs)
	{
		const std::shared_ptr<CJob> pJob = pWeakJob.lock();
		if(pJob)
			pJob->Abort();
	}
	m_pShared->m_vJobs.clear();
}
