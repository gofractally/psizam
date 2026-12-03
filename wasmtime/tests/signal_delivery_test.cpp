// A signal sent to the process, with a handler, while an engine exists
// (gofractally/psizam#9). A program of its own, because which thread the
// kernel gives such a signal to depends on the mask of every thread.
//
// On macOS wasmtime catches traps on a thread of its own that waits on a
// Mach port. A handled signal delivered to that thread interrupts the wait,
// and the next trap kills the process. The shim makes the engine with every
// signal blocked (pzwt_engine_new), which that thread inherits. Here every
// thread of the program blocks SIGUSR1 once the engine exists and has
// trapped once, so the engine's own threads are the only ones the kernel
// could choose if they did not block it too; then the process signals
// itself while it traps. Without the mask this dies (SIGBUS) within seconds.
#include <psizam/wasmtime_backend.hpp>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <thread>

#include <pthread.h>
#include <unistd.h>

namespace wt = psizam::wasmtime;

namespace
{
   struct host
   {
   };

   const char* const module_text = R"((module
  (memory (export "memory") 1)
  (func (export "load") (param i32) (result i32) (i32.load (local.get 0)))
  (func (export "unreachable") unreachable)))";

   std::atomic<unsigned long> handled{0};
   void on_signal(int) { handled.fetch_add(1, std::memory_order_relaxed); }

   bool traps(auto&& f)
   {
      try
      {
         f();
      }
      catch (const wt::trap&)
      {
         return true;
      }
      return false;
   }
}  // namespace

int main()
{
   std::signal(SIGUSR1, on_signal);

   wt::runtime<host>  rt{wt::engine_options{}};
   host               h;
   wt::instance<host> inst(rt, rt.compile(std::string_view{module_text}), h, wt::instance_limits{});
   // One trap, so that whatever the engine starts lazily has started.
   if (!traps([&] { inst.call<uint32_t, uint32_t>("load", 0x7fff0000u); }))
   {
      std::puts("signal_delivery: expected a trap");
      return 1;
   }

   sigset_t set;
   sigemptyset(&set);
   sigaddset(&set, SIGUSR1);
   pthread_sigmask(SIG_BLOCK, &set, nullptr);

   using clock      = std::chrono::steady_clock;
   const auto until = clock::now() + std::chrono::seconds(5);
   unsigned long sent = 0;
   std::thread   sender([&] {
      while (clock::now() < until)
      {
         kill(getpid(), SIGUSR1);
         ++sent;
         std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
   });
   unsigned long count = 0;
   bool          ok    = true;
   while (clock::now() < until)
   {
      ok = ok && traps([&] { inst.call<uint32_t, uint32_t>("load", 0x7fff0000u); });
      ok = ok && traps([&] { inst.call("unreachable"); });
      count += 2;
   }
   sender.join();
   std::printf("signal_delivery: %lu traps, %lu signals sent to the process, %lu handled\n", count,
               sent, handled.load());
   if (!ok || count < 1000 || sent < 1000)
   {
      std::puts("signal_delivery: FAILED");
      return 1;
   }
   std::puts("signal_delivery: ok");
   return 0;
}
