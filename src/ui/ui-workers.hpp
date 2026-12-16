/* Worker threads the docks and dialogs start for one network call (a write to MediaMTX, a fix, a test of a server
 * profile), so the UI never waits on it. They are counted: module unload (ctd_ui_workers_shutdown, first thing in
 * obs_module_unload) stops new ones, aborts the calls that poll interrupt(), and waits for the rest before anything
 * they use (issues, servers, libcurl) goes. The same pattern as the template-kit downloads in overlays-dock.cpp. */
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace ctd::workers {

struct Pool {
	std::mutex mutex;
	std::condition_variable idle;
	int running = 0;
	std::atomic<bool> stopping{false};
};

inline Pool &pool()
{
	static Pool p;
	return p;
}

/* true once the module is unloading: a worker skips what is left, and posts nothing back to the UI */
inline bool stopping()
{
	return pool().stopping.load();
}

/* for mtx_api_server.interrupt and the like: non-zero aborts the call */
inline int interrupt(void *)
{
	return stopping() ? 1 : 0;
}

/* Runs fn() on a counted thread. False (fn not run) once the module is unloading. */
template<typename Fn> bool run(Fn fn)
{
	Pool &p = pool();
	{
		std::lock_guard<std::mutex> lock(p.mutex);
		if (p.stopping.load())
			return false;
		p.running++;
	}
	auto job = std::make_unique<Fn>(std::move(fn));
	std::thread([job = std::move(job), &p]() mutable {
		(*job)();
		job.reset(); /* its captures go before the count does */
		std::lock_guard<std::mutex> lock(p.mutex);
		p.running--;
		p.idle.notify_all();
	}).detach();
	return true;
}

} // namespace ctd::workers
