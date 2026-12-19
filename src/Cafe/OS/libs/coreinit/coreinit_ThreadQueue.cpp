#include "Cafe/OS/common/OSCommon.h"
#include "Cafe/OS/libs/coreinit/coreinit_Thread.h"

#if defined(__linux__)
#include <dlfcn.h>
#include <cxxabi.h>
#include <map>
#include <mutex>
#include <tuple>
#include <unordered_map>
#endif
#include <chrono>
#include "Cafe/HW/Latte/Renderer/Vulkan/ClaudeDiag.h"
#include <algorithm>
#include "Cafe/HW/Espresso/PPCState.h"

// Diagnostics: how long do emulated game threads spend blocked, and where do they block?
namespace ClaudeWait
{
#if defined(__linux__)
	struct Start
	{
		std::chrono::steady_clock::time_point t;
		std::string name;
		uint32 lr;
		void* hostRet;
	};
	struct Agg
	{
		uint64 ns = 0;
		uint32 count = 0;
		uint64 maxNs = 0;
	};
	static std::mutex s_mutex;
	static std::unordered_map<void*, Start> s_starts;
	static std::map<std::tuple<std::string, uint32, void*>, Agg> s_agg;

	static void Begin(void* thread, const char* name, void* hostRet)
	{
		if (!ClaudeDiag::detailedLog)
			return;
		Start st;
		st.t = std::chrono::steady_clock::now();
		if (name)
		{
			size_t n = 0;
			while (n < 24 && name[n])
				n++;
			st.name.assign(name, n);
			for (auto& c : st.name)
				if ((unsigned char)c < 32 || (unsigned char)c > 126)
					c = '?';
		}
		auto* inst = PPCInterpreter_getCurrentInstance();
		st.lr = inst ? inst->spr.LR : 0;
		st.hostRet = hostRet;
		std::lock_guard<std::mutex> lock(s_mutex);
		s_starts[thread] = std::move(st);
	}

	static void End(void* thread)
	{
		if (!ClaudeDiag::detailedLog)
			return;
		auto now = std::chrono::steady_clock::now();
		std::lock_guard<std::mutex> lock(s_mutex);
		auto it = s_starts.find(thread);
		if (it == s_starts.end())
			return;
		uint64 ns = (uint64)std::chrono::duration_cast<std::chrono::nanoseconds>(now - it->second.t).count();
		Agg& a = s_agg[std::make_tuple(it->second.name, it->second.lr, it->second.hostRet)];
		a.ns += ns;
		a.count++;
		a.maxNs = std::max(a.maxNs, ns);
		s_starts.erase(it);
	}
#else
	static void Begin(void*, const char*, void*) {}
	static void End(void*) {}
#endif
}

std::string ClaudeWait_TakeReport()
{
#if defined(__linux__)
	std::map<std::tuple<std::string, uint32, void*>, ClaudeWait::Agg> agg;
	{
		std::lock_guard<std::mutex> lock(ClaudeWait::s_mutex);
		agg.swap(ClaudeWait::s_agg);
	}
	std::vector<std::pair<std::tuple<std::string, uint32, void*>, ClaudeWait::Agg>> v(agg.begin(), agg.end());
	std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second.ns > b.second.ns; });
	std::string out;
	int shown = 0;
	for (auto& e : v)
	{
		if (shown++ >= 14)
			break;
		std::string sym = "?";
		Dl_info info;
		if (std::get<2>(e.first) && dladdr(std::get<2>(e.first), &info) && info.dli_sname)
		{
			int status = 0;
			char* dem = abi::__cxa_demangle(info.dli_sname, nullptr, nullptr, &status);
			sym = dem ? dem : info.dli_sname;
			free(dem);
			if (sym.size() > 40)
				sym.resize(40);
		}
		out += fmt::format("\n  {:>6} ms in {:>5} waits (longest {} ms) | thread '{}' | game caller=0x{:08x} | via {}", e.second.ns / 1000000, e.second.count, e.second.maxNs / 1000000, std::get<0>(e.first), std::get<1>(e.first), sym);
	}
	return out;
#else
	return {};
#endif
}

namespace coreinit
{

	// puts the thread on the waiting queue and changes state to WAITING
	// relinquishes timeslice
	// always uses thread->waitQueueLink
	void OSThreadQueueInternal::queueAndWait(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(thread->waitQueueLink.next == nullptr && thread->waitQueueLink.prev == nullptr);
		thread->currentWaitQueue = this;
		this->addThreadByPriority(thread, &thread->waitQueueLink);
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
		thread->state = OSThread_t::THREAD_STATE::STATE_WAITING;
		ClaudeWait::Begin(thread, thread->threadName.GetPtr(), __builtin_return_address(0));
		PPCCore_switchToSchedulerWithLock();
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
	}

	void OSThreadQueueInternal::queueOnly(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		cemu_assert_debug(thread->waitQueueLink.next == nullptr && thread->waitQueueLink.prev == nullptr);
		thread->currentWaitQueue = this;
		this->addThreadByPriority(thread, &thread->waitQueueLink);
		cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_RUNNING);
		thread->state = OSThread_t::THREAD_STATE::STATE_WAITING;
		ClaudeWait::Begin(thread, thread->threadName.GetPtr(), __builtin_return_address(0));
	}

	// remove thread from wait queue and wake it up
	void OSThreadQueueInternal::cancelWait(OSThread_t* thread)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		this->removeThread(thread, &thread->waitQueueLink);
		ClaudeWait::End(thread);
		thread->state = OSThread_t::THREAD_STATE::STATE_READY;
		thread->currentWaitQueue = nullptr;
		coreinit::__OSAddReadyThreadToRunQueue(thread);
		// todo - if waking up a thread on the same core with higher priority, reschedule
	}

	void OSThreadQueueInternal::addThread(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		// insert after tail
		if (tail.IsNull())
		{
			threadLink->next = nullptr;
			threadLink->prev = nullptr;
			head = thread;
			tail = thread;
		}
		else
		{
			threadLink->next = nullptr;
			threadLink->prev = tail;
			_getThreadLink(tail.GetPtr(), linkOffset)->next = thread;
			tail = thread;
		}
		_debugCheckChain(thread, threadLink);
	}

	void OSThreadQueueInternal::addThreadByPriority(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(tail.IsNull() == head.IsNull()); // either must be set or none at all
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		if (tail.IsNull())
		{
			threadLink->next = nullptr;
			threadLink->prev = nullptr;
			head = thread;
			tail = thread;
		}
		else
		{
			// insert towards tail based on priority
			OSThread_t* threadItr = tail.GetPtr();
			while (threadItr && threadItr->effectivePriority > thread->effectivePriority)
				threadItr = _getThreadLink(threadItr, linkOffset)->prev.GetPtr();
			if (threadItr == nullptr)
			{
				// insert in front
				threadLink->next = head;
				threadLink->prev = nullptr;
				_getThreadLink(head.GetPtr(), linkOffset)->prev = thread;
				head = thread;
			}
			else
			{
				threadLink->prev = threadItr;
				threadLink->next = _getThreadLink(threadItr, linkOffset)->next;
				if (_getThreadLink(threadItr, linkOffset)->next)
				{
					OSThread_t* threadAfterItr = _getThreadLink(threadItr, linkOffset)->next.GetPtr();
					_getThreadLink(threadAfterItr, linkOffset)->prev = thread;
					_getThreadLink(threadItr, linkOffset)->next = thread;
				}
				else
				{
					tail = thread;
					_getThreadLink(threadItr, linkOffset)->next = thread;
				}
			}
		}
		_debugCheckChain(thread, threadLink);
	}

	void OSThreadQueueInternal::removeThread(OSThread_t* thread, OSThreadLink* threadLink)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		size_t linkOffset = getLinkOffset(thread, threadLink);
		_debugCheckChain(thread, threadLink);
		if (threadLink->prev)
			_getThreadLink(threadLink->prev.GetPtr(), linkOffset)->next = threadLink->next;
		else
			head = threadLink->next;
		if (threadLink->next)
			_getThreadLink(threadLink->next.GetPtr(), linkOffset)->prev = threadLink->prev;
		else
			tail = threadLink->prev;

		threadLink->next = nullptr;
		threadLink->prev = nullptr;
	}

	// counterpart for queueAndWait
	// if reschedule is true then scheduler will switch to woken up thread (if it is runnable on the same core)
	// sharedPriorityAndAffinityWorkaround is currently a hack/placeholder for some special cases. A proper fix likely involves handling all the nuances of thread effective priority
	void OSThreadQueueInternal::wakeupEntireWaitQueue(bool reschedule, bool sharedPriorityAndAffinityWorkaround)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		bool shouldReschedule = false;
		while (OSThread_t* thread = takeFirstFromQueue(offsetof(OSThread_t, waitQueueLink)))
		{
			cemu_assert_debug(thread->state == OSThread_t::THREAD_STATE::STATE_WAITING);
			//cemu_assert_debug(thread->suspendCounter == 0);
			ClaudeWait::End(thread);
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->currentWaitQueue = nullptr;
			coreinit::__OSAddReadyThreadToRunQueue(thread);
			if (reschedule && thread->suspendCounter == 0 && PPCInterpreter_getCurrentInstance() && __OSCoreShouldSwitchToThread(coreinit::OSGetCurrentThread(), thread, sharedPriorityAndAffinityWorkaround))
				shouldReschedule = true;
		}
		if (shouldReschedule)
			PPCCore_switchToSchedulerWithLock();
	}

	// counterpart for queueAndWait
	// if reschedule is true then scheduler will switch to woken up thread (if it is runnable on the same core)
	void OSThreadQueueInternal::wakeupSingleThreadWaitQueue(bool reschedule, bool sharedPriorityAndAffinityWorkaround)
	{
		cemu_assert_debug(__OSHasSchedulerLock());
		OSThread_t* thread = takeFirstFromQueue(offsetof(OSThread_t, waitQueueLink));
		cemu_assert_debug(thread);
		bool shouldReschedule = false;
		if (thread)
		{
			ClaudeWait::End(thread);
			thread->state = OSThread_t::THREAD_STATE::STATE_READY;
			thread->currentWaitQueue = nullptr;
			coreinit::__OSAddReadyThreadToRunQueue(thread);
			if (reschedule && thread->suspendCounter == 0 && PPCInterpreter_getCurrentInstance() && __OSCoreShouldSwitchToThread(coreinit::OSGetCurrentThread(), thread, sharedPriorityAndAffinityWorkaround))
				shouldReschedule = true;
		}
		if (shouldReschedule)
			PPCCore_switchToSchedulerWithLock();
	}

}
