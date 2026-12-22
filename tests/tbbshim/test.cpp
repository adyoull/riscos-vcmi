// Host test of riscos/tbb (the oneTBB stand-in). Built four times by
// run.sh: with ThreadSanitizer and with AddressSanitizer + UBSan, each as on
// one core and with -DTEAM (as with MWC: 3 helper threads for parallel_for,
// task threads on "worker cores").
#include <tbb/parallel_for.h>
#include <tbb/parallel_reduce.h>
#include <tbb/parallel_invoke.h>
#include <tbb/blocked_range2d.h>
#include <tbb/task_group.h>
#include <tbb/task_arena.h>
#include <tbb/global_control.h>
#include <tbb/concurrent_hash_map.h>
#include <tbb/concurrent_vector.h>
#include <tbb/concurrent_queue.h>
#include <tbb/concurrent_unordered_set.h>
#include <tbb/concurrent_unordered_map.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <future>
#include <string>
#include <thread>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if(!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); ++failures; } } while(0)

struct StrHash {
	static std::size_t hash(const std::string & s) { return std::hash<std::string>()(s); }
	static bool equal(const std::string & a, const std::string & b) { return a == b; }
};

// VCMI's lib/AsyncRunner.h, as it uses the arena and group.
class AsyncRunner {
	tbb::task_arena arena;
	tbb::task_group taskGroup;
	tbb::global_control control;
	static int size() { return std::max(tbb::this_task_arena::max_concurrency(), 4); }
public:
	AsyncRunner() : arena(size()), control(tbb::global_control::max_allowed_parallelism, size()) {}
	template<typename F> void run(F && f) { arena.enqueue(taskGroup.defer(std::forward<F>(f))); }
	void wait() { taskGroup.wait(); }
	~AsyncRunner() { wait(); }
};

// the RISC OS progress hook (riscos/riscos_progress.h), counted
static std::atomic<int> progressCalls{0};
static std::atomic<int> progressOnWorker{0};
extern "C" void riscos_progress_hook(void) { progressCalls++; if(tbb::detail::onWorkerCore) progressOnWorker++; }

#if defined(RISCOS_MWC)
// On RISC OS (build-riscos.sh): as riscos_platform.cpp decides, from MWC's
// variables and VCMI$MWC / VCMI$MWCLoops. Run it with MWC loaded and not.
#include <cstdlib>
#include <cstring>
#include <kernel.h>
#include <swis.h>
static int envInt(const char * n) { const char * v = std::getenv(n); return (v && *v) ? std::atoi(v) : -1; }
static int mwcWorkers() { int c = envInt("MWC$Cores"); if(envInt("MWC$Level") < 0 || envInt("VCMI$MWC") == 0 || c < 2) return 0; return c - 1; }
extern "C" int riscos_mwc_pool(void) { return mwcWorkers() > 0; }
extern "C" int riscos_mwc_loop_threads(void) { return envInt("VCMI$MWCLoops") == 0 ? 0 : mwcWorkers(); }
static int expectedConcurrency() { return 1 + riscos_mwc_loop_threads(); }
#define TEAM_IF_MWC (riscos_mwc_pool() != 0)
// the core this thread runs on (0: core 0), from MWC; -1 without MWC
static int currentCore()
{
	static int swi = [] { _kernel_swi_regs r; r.r[1] = reinterpret_cast<int>("MWC_CurrentCore");
		return _kernel_swi(OS_SWINumberFromString, &r, &r) ? -1 : r.r[0]; }();
	if(swi < 0) return -1;
	_kernel_swi_regs r;
	return _kernel_swi(swi, &r, &r) ? -1 : r.r[0];
}
#elif defined(TEAM)
// as riscos_platform.cpp says with MWC loaded (3 worker cores)
extern "C" int riscos_mwc_pool(void) { return 1; }
extern "C" int riscos_mwc_loop_threads(void) { return 3; }
static int expectedConcurrency() { return 4; }
#define TEAM_IF_MWC true
#else
static int expectedConcurrency() { return 1; }
#define TEAM_IF_MWC false
#endif

static void loops()
{
	std::vector<int> v(1000, 0);
	tbb::parallel_for(tbb::blocked_range<size_t>(0, v.size()), [&](const tbb::blocked_range<size_t> & r) {
		for(size_t i = r.begin(); i != r.end(); ++i) v[i] += 1;
	});
	tbb::parallel_for(0, 1000, [&](int i) { v[i] += 1; });
	bool all2 = true;
	for(int x : v) all2 = all2 && x == 2;
	CHECK(all2);
	int calls = 0;
	tbb::parallel_for(tbb::blocked_range<size_t>(5, 5), [&](const tbb::blocked_range<size_t> &) { ++calls; });
	CHECK(calls == 0);  // empty range: body not called

	// pieces: every index exactly once, at most 16 pieces, none below the
	// grain size (but the last), the progress hook between pieces
	for(size_t n : {1u, 2u, 15u, 16u, 17u, 100u, 1000u, 12345u})
		for(size_t g : {1u, 3u, 10u, 2000u})
		{
			std::vector<int> seen(n, 0);
			std::atomic<int> pieces{0}, small{0};
			int before = progressCalls;
			tbb::parallel_for(tbb::blocked_range<size_t>(0, n, g), [&](const tbb::blocked_range<size_t> & r) {
				pieces++;
				if(r.size() < g && r.end() != n) small++;
				for(size_t i = r.begin(); i != r.end(); ++i) seen[i]++;
			});
			bool once = true;
			for(int x : seen) once = once && x == 1;
			CHECK(once);
			CHECK(pieces >= 1 && pieces <= 16);
			CHECK(small == 0);
			if(expectedConcurrency() > 1)
				CHECK(progressCalls - before <= pieces); // after the caller's own pieces only
			else
				CHECK(progressCalls - before == pieces);
		}
	{
		int before = progressCalls;
		tbb::parallel_for(0, 640, [&](int) {});
		if(expectedConcurrency() > 1)
			CHECK(progressCalls - before <= 16);
		else
			CHECK(progressCalls - before == 10); // every 64th index
	}

	int cells = 0;
	tbb::parallel_for(tbb::blocked_range2d<int>(0, 7, 2, 0, 9, 2), [&](const tbb::blocked_range2d<int> & r) {
		for(int y = r.rows().begin(); y < r.rows().end(); ++y)
			for(int x = r.cols().begin(); x < r.cols().end(); ++x) ++cells;
	});
	CHECK(cells == 63);

	int maxY = tbb::parallel_reduce(tbb::blocked_range<int>(0, 50), -1,
		[](const tbb::blocked_range<int> & r, int m) { for(int i = r.begin(); i < r.end(); ++i) if(i % 7 == 0) m = std::max(m, i); return m; },
		[](int a, int b) { return std::max(a, b); });
	CHECK(maxY == 49);
	CHECK(tbb::parallel_reduce(tbb::blocked_range<int>(3, 3), 42,
		[](const tbb::blocked_range<int> &, int) { return 0; }, [](int a, int) { return a; }) == 42);

	int a = 0, b = 0;
	tbb::parallel_invoke([&] { a = 1; }, [&] { b = 2; });
	CHECK(a == 1 && b == 2);
	CHECK(tbb::this_task_arena::current_thread_index() == 0);
}

// Four tasks that each wait until all four have started: needs 4 workers at once.
// What only the team (MWC) changes; checked both ways.
static void team()
{
	CHECK(tbb::this_task_arena::max_concurrency() == expectedConcurrency());
	CHECK(tbb::global_control::active_value(tbb::global_control::max_allowed_parallelism) == std::size_t(expectedConcurrency()));

	// AINodeStorage::calculateHeroChain: a result list per thread index
	const int maxConcurrency = tbb::this_task_arena::max_concurrency();
	std::vector<std::vector<int>> results(maxConcurrency);
	std::atomic<int> badIndex{0};
	tbb::parallel_for(tbb::blocked_range<size_t>(0, 5000, 10), [&](const tbb::blocked_range<size_t> & r) {
		int t = tbb::this_task_arena::current_thread_index();
		if(t < 0 || t >= maxConcurrency) { badIndex++; return; }
		for(size_t i = r.begin(); i != r.end(); ++i) results[t].push_back(int(i));
	});
	CHECK(badIndex == 0);
	long sum = 0; size_t count = 0;
	for(auto & v : results) { count += v.size(); for(int x : v) sum += x; }
	CHECK(count == 5000 && sum == 4999L * 5000 / 2);

	// a parallel_for inside a piece runs serially, in that piece's thread
	std::atomic<int> inner{0}, innerOtherThread{0};
	tbb::parallel_for(tbb::blocked_range<int>(0, 8), [&](const tbb::blocked_range<int> & r) {
		for(int i = r.begin(); i < r.end(); ++i)
		{
			int me = tbb::this_task_arena::current_thread_index();
			tbb::parallel_for(0, 100, [&](int) { inner++; if(tbb::this_task_arena::current_thread_index() != me) innerOtherThread++; });
		}
	});
	CHECK(inner == 800 && innerOtherThread == 0);

	// an exception in any piece reaches the caller; the loop still finishes
	bool thrown = false;
	try {
		tbb::parallel_for(tbb::blocked_range<int>(0, 64), [&](const tbb::blocked_range<int> & r) {
			if(r.begin() <= 37 && 37 < r.end()) throw std::runtime_error("piece");
		});
	} catch(const std::runtime_error &) { thrown = true; }
	CHECK(thrown);
	thrown = false;
	try { tbb::parallel_for(0, 1000, [&](int i) { if(i == 999) throw 5; }); } catch(int) { thrown = true; }
	CHECK(thrown);

	// several threads at once (the AI's and the client's loops)
	std::vector<std::thread> ts;
	std::atomic<long> total{0};
	for(int t = 0; t < 4; ++t)
		ts.emplace_back([&] {
			for(int k = 0; k < 50; ++k)
				tbb::parallel_for(tbb::blocked_range<int>(0, 1000), [&](const tbb::blocked_range<int> & r) {
					long s = 0; for(int i = r.begin(); i < r.end(); ++i) s += i; total += s; });
		});
	for(auto & t : ts) t.join();
	CHECK(total == 4L * 50 * (999L * 1000 / 2));

	// task threads: on a worker core with MWC, and then not the sound's hook
	std::atomic<int> onWorker{-1};
	int hookOnWorkerBefore = progressOnWorker;
	{
		AsyncRunner runner;
		runner.run([&] {
			onWorker = tbb::detail::onWorkerCore ? 1 : 0;
			tbb::parallel_for(tbb::blocked_range<int>(0, 100), [](const tbb::blocked_range<int> &) {});
		});
	}
	CHECK(onWorker == (TEAM_IF_MWC ? 1 : 0));
	CHECK(progressOnWorker == hookOnWorkerBefore); // never from a worker core
	CHECK(tbb::this_task_arena::current_thread_index() == 0);
}

#ifdef RISCOS_MWC
// On the machine: which cores the pieces and a task ran on, and how long a
// heavy loop takes (compare a run with VCMI$MWC 0).
static void cores()
{
	std::atomic<unsigned> seen{0};
	std::atomic<int> taskCore{-2};
	auto heavy = [&](const tbb::blocked_range<int> & r) {
		int c = currentCore(); if(c >= 0 && c < 32) seen |= 1u << c;
		volatile double x = 0; for(int i = r.begin(); i < r.end(); ++i) for(int k = 0; k < 2000; ++k) x = x + double(i % 7) * 1.0000001;
	};
	auto t0 = std::chrono::steady_clock::now();
	tbb::parallel_for(tbb::blocked_range<int>(0, 16000), heavy);
	auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
	{ AsyncRunner runner; runner.run([&] { taskCore = currentCore(); }); }
	std::printf("MWC workers %d, loop helpers %d: heavy loop %lld ms; pieces ran on cores mask %x; a task ran on core %d; main thread on core %d\n",
		mwcWorkers(), riscos_mwc_loop_threads(), (long long)ms, seen.load(), taskCore.load(), currentCore());
	if(riscos_mwc_pool())
	{
		CHECK(taskCore >= 1);                       // a task thread on a worker core
		if(riscos_mwc_loop_threads() > 0) CHECK((seen & ~1u) != 0);  // pieces on worker cores too
	}
	else
		CHECK(taskCore <= 0 && seen <= 1u);         // all on core 0 (or no MWC: -1)
}
#endif

static void blockingWorkers()
{
	std::mutex m; std::condition_variable cv; int started = 0;
	std::atomic<int> done{0};
	{
		AsyncRunner runner;
		for(int i = 0; i < 4; ++i)
			runner.run([&] {
				std::unique_lock l(m);
				++started; cv.notify_all();
				bool ok = cv.wait_for(l, std::chrono::seconds(10), [&] { return started == 4; });
				if(ok) ++done;
			});
		runner.wait();
	}
	CHECK(done == 4);
}

// A task that waits for a task queued after it (VCMI's AI does this): with a
// fixed pool of 4 already busy, the fifth must still run.
static void moreBlockedThanWorkers()
{
	std::promise<void> fifth; auto f = fifth.get_future().share();
	std::atomic<int> done{0};
	AsyncRunner runner;
	for(int i = 0; i < 4; ++i)
		runner.run([&, f] { if(f.wait_for(std::chrono::seconds(10)) == std::future_status::ready) ++done; });
	runner.run([&] { fifth.set_value(); ++done; });
	runner.wait();
	CHECK(done == 5);
}

// wait() can be called while tasks submit more tasks (re-entrant, as AsyncRunner says).
static void nestedSubmit()
{
	std::atomic<int> n{0};
	AsyncRunner runner;
	for(int i = 0; i < 8; ++i)
		runner.run([&] { ++n; runner.run([&] { ++n; }); });
	runner.wait();
	CHECK(n == 16);
}

static void hashMap()
{
	using Map = tbb::concurrent_hash_map<std::string, std::pair<int, int>, StrHash>;
	Map map;
	std::vector<std::thread> ts;
	for(int t = 0; t < 8; ++t)
		ts.emplace_back([&, t] {
			for(int i = 0; i < 2000; ++i) {
				std::string key = "k" + std::to_string(i % 50);
				Map::accessor acc;
				if(map.find(acc, key)) acc->second.first += 1;
				else { acc.release(); map.emplace(key, std::pair<int, int>{1, t}); }
				Map::const_accessor cacc;
				if(map.find(cacc, key)) (void)cacc->second.second;
			}
		});
	for(auto & t : ts) t.join();
	CHECK(map.size() == 50);
	long total = 0;
	for(auto & kv : map) total += kv.second.first;
	// a lost race between find and emplace drops one count; not more than one per key per thread
	CHECK(total > 16000 - 50 * 8 && total <= 16000);

	Map::accessor acc;
	CHECK(map.insert(acc, std::string("new")));      // created
	acc->second = {7, 7};
	acc.release();
	CHECK(!map.insert(acc, std::string("new")));     // already there
	CHECK(acc->second.first == 7);
	CHECK(map.erase(acc));                            // erase through an accessor
	CHECK(acc.empty());
	CHECK(map.count("new") == 0);
	Map::const_accessor c;
	CHECK(!map.find(c, "missing") && c.empty());
	CHECK(map.insert(Map::value_type("v", {1, 2})) && !map.insert(Map::value_type("v", {3, 4})));
	Map copy = map;
	CHECK(copy.size() == map.size());
}

static void containers()
{
	tbb::concurrent_vector<int> v;
	tbb::concurrent_unordered_set<int> s;
	tbb::concurrent_unordered_map<int, int> um;
	tbb::concurrent_queue<std::unique_ptr<int>> q;
	std::vector<std::thread> ts;
	for(int t = 0; t < 8; ++t)
		ts.emplace_back([&, t] {
			for(int i = 0; i < 500; ++i) {
				v.push_back(i); v.emplace_back(-i);
				s.insert(i % 100);
				um.emplace(t * 1000 + i, i);
				q.push(std::make_unique<int>(i));
			}
		});
	for(auto & t : ts) t.join();
	CHECK(v.size() == 8000);
	CHECK(s.size() == 100 && s.count(42) == 1);
	CHECK(um.size() == 4000 && um.at(7005) == 5);
	int popped = 0; std::unique_ptr<int> p;
	while(q.try_pop(p)) ++popped;
	CHECK(popped == 4000 && q.empty());
	v.clear(); CHECK(v.empty());
}

int main()
{
	loops();
	team();
#ifdef RISCOS_MWC
	cores();
#endif
	blockingWorkers();
	moreBlockedThanWorkers();
	nestedSubmit();
	hashMap();
	containers();
	std::printf("%s (%d failures)\n", failures ? "FAILED" : "PASS", failures);
	return failures ? 1 : 0;
}
