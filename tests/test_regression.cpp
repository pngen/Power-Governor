// Power Governor - regression tests for reservation/budget accounting, recovery, and coordinator
// fencing. The coordinator cases drive real powergovernor run-coordinator processes over TCP.
#include "test_framework.hpp"
#include "powergovernor/governor.hpp"
#include "powergovernor/net.hpp"
#include "powergovernor/protocol.hpp"
#include <windows.h>
#include <cstdio>
#include <string>
#include <vector>
using namespace pg;

namespace {

PowerBudget make_budget(std::uint64_t id, std::optional<std::uint64_t> parent, double hard_max) {
  PowerBudget b;
  b.id = BudgetId::from_raw(id);
  b.generation = BudgetGeneration::first();
  b.domain = PowerDomainId::from_raw(id);
  if (parent) b.parent = BudgetId::from_raw(*parent);
  b.hard_max = Watts(hard_max);
  b.name = "b" + std::to_string(id);
  return b;
}

AuthorityEnvelope env1() {
  AuthorityEnvelope e; e.epoch = CoordinatorEpoch::first(); e.boot = WorkerBootId::from_raw(1);
  return e;
}

ReservationId plan(ReservationManager& rm, BudgetId budget, double watts, Timestamp now, Duration validity) {
  auto p = rm.plan(WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(1), budget,
                   Watts(watts), Joules(0), PolicyGeneration::first(), DeviceGeneration::first(), env1(), now, validity);
  if (!p.ok) throw std::runtime_error("plan failed: " + p.reason);
  return p.id;
}

void init_gov(Governor& gov) {
  PowerPolicy pol = PowerPolicy::defaults();
  pol.device_hard_cap = Watts(402.0); pol.fleet_hard_cap = Watts(5000.0);
  pol.generation = PolicyGeneration::first();
  if (!gov.install_policy(pol)) throw std::runtime_error("policy install failed");
  gov.install_budget(make_budget(1, std::nullopt, 450.0));
  gov.install_budget(make_budget(2, 1, 402.0));
}

GovernorConfig gov_cfg() {
  GovernorConfig cfg; cfg.id = GovernorId::allocate(); cfg.node = NodeId::from_raw(1);
  cfg.boot = WorkerBootId::from_raw(1); cfg.epoch = CoordinatorEpoch::first();
  return cfg;
}

std::string temp_file(const char* tag) {
  static int n = 0;
  return "pg_regression_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++n) + "_" + tag + ".bin";
}

// A persisted governor state written field by field in the documented order.
struct CraftedBudget { std::uint64_t id, parent; double hard_max; };
struct CraftedReservation { std::uint64_t id, budget; double power; std::uint8_t state; };
std::vector<std::uint8_t> crafted_state(std::uint64_t epoch, std::uint64_t policy_gen,
                                        const std::vector<CraftedBudget>& budgets,
                                        const std::vector<CraftedReservation>& reservations) {
  BinWriter w;
  w.u64(epoch); w.u64(1); w.u64(1); w.u64(policy_gen); w.str("crafted");
  w.bool_(false); w.bool_(false); w.bool_(false); w.bool_(false);
  w.u32(static_cast<std::uint32_t>(budgets.size()));
  for (const auto& b : budgets) {
    w.u64(b.id); w.u64(1); w.u64(b.id); w.u64(b.parent); w.str("crafted");
    w.f64(b.hard_max); w.f64(0.0); w.f64(0.0); w.f64(0.0); w.i64(0); w.i64(500000000); w.i32(50); w.bool_(true);
  }
  w.u32(static_cast<std::uint32_t>(reservations.size()));
  for (const auto& r : reservations) {
    w.u64(r.id); w.u64(r.budget); w.u64(1); w.u8(1);
    w.f64(r.power); w.f64(0.0);
    w.u64(1); w.u64(1); w.u64(1);
    w.u64(1); w.u64(1);
    w.i64(1000000000); w.i64(5000000000LL);
    w.u8(r.state);
    w.f64(r.power); w.f64(0.0);
  }
  w.u32(0);
  PersistEnvelope e; e.blob = w.take();
  return encode_envelope(e);
}

}  // namespace

// An activated reservation books its power once: the capacity moves from reserved to used.
TEST(regression_lib_activation_books_power_once) {
  TestClock clk(Timestamp::from_ns(1000000000LL));
  BudgetManager bm; CHECK(bm.install(make_budget(1, std::nullopt, 100.0)));
  ReservationManager rm;
  const ReservationId id = plan(rm, BudgetId::from_raw(1), 60.0, clk.now(), Duration::seconds(5));
  CHECK(rm.reserve(id, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(rm.admit(id, clk.now()).ok);
  CHECK(rm.activate(id, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(bm.reserved(BudgetId::from_raw(1)).value() + bm.used(BudgetId::from_raw(1)).value(), 60.0, 1e-9);
  CHECK_NEAR(bm.available(BudgetId::from_raw(1)).value(), 40.0, 1e-9);
  CHECK(bm.accounting_consistent());
  CHECK(rm.release(id, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(bm.available(BudgetId::from_raw(1)).value(), 100.0, 1e-9);
}

// Releasing a reservation that never activated returns only its own capacity.
TEST(regression_lib_release_returns_only_own_capacity) {
  TestClock clk(Timestamp::from_ns(1000000000LL));
  BudgetManager bm; CHECK(bm.install(make_budget(1, std::nullopt, 200.0)));
  ReservationManager rm;
  const ReservationId x = plan(rm, BudgetId::from_raw(1), 30.0, clk.now(), Duration::seconds(5));
  CHECK(rm.reserve(x, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(rm.activate(x, bm, BudgetGeneration::first(), clk.now()).ok);
  const double used_x = bm.used(BudgetId::from_raw(1)).value();
  const ReservationId y = plan(rm, BudgetId::from_raw(1), 20.0, clk.now(), Duration::seconds(5));
  CHECK(rm.reserve(y, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(rm.release(y, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(bm.used(BudgetId::from_raw(1)).value(), used_x, 1e-9);
  CHECK(rm.release(x, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(bm.reserved(BudgetId::from_raw(1)).value(), 0.0, 1e-9);
  CHECK_NEAR(bm.used(BudgetId::from_raw(1)).value(), 0.0, 1e-9);
  CHECK_NEAR(bm.available(BudgetId::from_raw(1)).value(), 200.0, 1e-9);
}

// A reservation that expires while holding capacity can still be released, returning it.
TEST(regression_lib_expired_reservation_capacity_is_returned) {
  TestClock clk(Timestamp::from_ns(1000000000LL));
  BudgetManager bm; CHECK(bm.install(make_budget(1, std::nullopt, 100.0)));
  ReservationManager rm;
  const ReservationId a = plan(rm, BudgetId::from_raw(1), 60.0, clk.now(), Duration::seconds(1));
  CHECK(rm.reserve(a, bm, BudgetGeneration::first(), clk.now()).ok);
  const ReservationId b = plan(rm, BudgetId::from_raw(1), 30.0, clk.now(), Duration::seconds(1));
  CHECK(rm.reserve(b, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(rm.admit(b, clk.now()).ok);
  clk.advance(Duration::seconds(2));
  CHECK(!rm.admit(a, clk.now()).ok);                                     // expired
  CHECK(!rm.activate(b, bm, BudgetGeneration::first(), clk.now()).ok);   // expired
  CHECK(!rm.audit_no_leaks(clk.now()));                                  // both still hold capacity
  CHECK(rm.release(a, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(rm.release(b, bm, BudgetGeneration::first(), clk.now()).ok);
  CHECK(!rm.release(a, bm, BudgetGeneration::first(), clk.now()).ok);    // release twice
  CHECK_NEAR(bm.available(BudgetId::from_raw(1)).value(), 100.0, 1e-9);
  CHECK(rm.audit_no_leaks(clk.now()));
}

// A budget can never be its own ancestor (walking the cycle would book a reservation repeatedly).
TEST(regression_lib_budget_cycles_rejected) {
  BudgetManager bm;
  CHECK(!bm.install(make_budget(5, 5, 100.0)));
  CHECK(bm.install(make_budget(6, 7, 100.0)));   // parent not installed yet: allowed
  CHECK(!bm.install(make_budget(7, 6, 100.0)));  // would close 6 -> 7 -> 6
  CHECK(bm.install(make_budget(7, std::nullopt, 100.0)));
  CHECK(bm.reserve(BudgetId::from_raw(6), Watts(10.0), ReservationId::from_raw(1), BudgetGeneration::first()));
  CHECK_NEAR(bm.reserved(BudgetId::from_raw(6)).value(), 10.0, 1e-9);
  CHECK_NEAR(bm.reserved(BudgetId::from_raw(7)).value(), 10.0, 1e-9);
}

// load() replaces the live state with the persisted one (the CLI recovers what it saved).
TEST(regression_lib_load_replaces_live_state) {
  TestClock clk(Timestamp::from_ns(1000000000LL)); FakeBackend fb;
  Governor gov(clk, fb, gov_cfg()); init_gov(gov);
  auto p = gov.plan_reservation(WorkloadId::from_raw(10), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(2),
                                BudgetId::from_raw(2), Watts(60), Joules(0), PolicyGeneration::first(),
                                DeviceGeneration::first(), clk.now(), Duration::seconds(30));
  CHECK(p.ok);
  CHECK(gov.reserve_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  const std::string f = temp_file("replace");
  CHECK(gov.save(f));
  Governor gov2(clk, fb, gov_cfg()); init_gov(gov2);   // the same setup the CLI performs before "recover"
  CHECK(gov2.load(f));
  CHECK(gov2.reservation_state(p.id) == ReservationState::RESERVED);
  CHECK_NEAR(gov2.budget_available(BudgetId::from_raw(2)).value(), 342.0, 1e-6);
  CHECK(gov2.release_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(gov2.budget_available(BudgetId::from_raw(2)).value(), 402.0, 1e-6);
  std::remove(f.c_str());
}

// A rejected load leaves the governor exactly as it was.
TEST(regression_lib_rejected_load_is_atomic) {
  TestClock clk(Timestamp::from_ns(1000000000LL)); FakeBackend fb;
  Governor gov(clk, fb, gov_cfg()); init_gov(gov);
  const std::string f = temp_file("atomic");
  std::string err;
  // A valid header, then a budget hierarchy that is impossible (budget 2 is its own parent).
  CHECK(persist_write(f, crafted_state(7, 5, {{1, 0, 450.0}, {2, 2, 402.0}}, {}), err));
  CHECK(!gov.load(f));
  CHECK(gov.current_policy().generation == PolicyGeneration::first());
  auto p = gov.plan_reservation(WorkloadId::from_raw(10), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(2),
                                BudgetId::from_raw(2), Watts(60), Joules(0), PolicyGeneration::first(),
                                DeviceGeneration::first(), clk.now(), Duration::seconds(30));
  CHECK(p.ok);
  CHECK(gov.reservation(p.id).authority.epoch == CoordinatorEpoch::first());
  CHECK(gov.reserve_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(gov.budget_available(BudgetId::from_raw(2)).value(), 342.0, 1e-6);
  std::remove(f.c_str());
}

// Recovery restores exactly the capacity held at save time and rejects a capacity-holding
// reservation whose budget does not exist.
TEST(regression_lib_recovered_accounting_matches_saved) {
  TestClock clk(Timestamp::from_ns(1000000000LL)); FakeBackend fb;
  Governor gov(clk, fb, gov_cfg()); init_gov(gov);
  auto p = gov.plan_reservation(WorkloadId::from_raw(10), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(2),
                                BudgetId::from_raw(2), Watts(60), Joules(0), PolicyGeneration::first(),
                                DeviceGeneration::first(), clk.now(), Duration::seconds(30));
  CHECK(p.ok);
  CHECK(gov.reserve_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  CHECK(gov.admit_reservation(p.id, clk.now()).ok);
  CHECK(gov.activate_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  const double before = gov.budget_available(BudgetId::from_raw(2)).value();
  const std::string f = temp_file("active");
  CHECK(gov.save(f));
  Governor gov2(clk, fb, gov_cfg());
  CHECK(gov2.load(f));
  CHECK_NEAR(gov2.budget_available(BudgetId::from_raw(2)).value(), before, 1e-6);
  CHECK(gov2.release_reservation(p.id, BudgetGeneration::first(), clk.now()).ok);
  CHECK_NEAR(gov2.budget_available(BudgetId::from_raw(2)).value(), 402.0, 1e-6);
  CHECK(gov2.accounting_consistent());
  std::remove(f.c_str());

  const std::string g = temp_file("orphan");
  std::string err;
  CHECK(persist_write(g, crafted_state(1, 1, {{1, 0, 450.0}}, {{77, 9, 60.0, 2 /* RESERVED */}}), err));
  Governor gov3(clk, fb, gov_cfg());
  CHECK(!gov3.load(g));
  std::remove(g.c_str());
}

// An observation the governor rejects (out-of-order timestamp) changes no device state.
TEST(regression_lib_rejected_observation_changes_nothing) {
  TestClock clk(Timestamp::from_ns(2000000000LL)); FakeBackend fb;
  Governor gov(clk, fb, gov_cfg()); init_gov(gov);
  BackendSample s; s.power = Watts(100.0); s.temperature = Celsius(50.0); s.provenance = EnergyProvenance::MEASURED;
  gov.observe_backend(s, Timestamp::from_ns(2000000000LL));
  BackendSample late = s; late.power = Watts(300.0);
  CHECK_THROWS(gov.observe_backend(late, Timestamp::from_ns(1000000000LL)));
  const Decision d = gov.decide_for(BudgetId::from_raw(2), WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT,
                                    Watts(50.0), Joules(0), 1.0, Timestamp::from_ns(2100000000LL));
  CHECK(d.verdict == DecisionVerdict::ALLOW);
}

// ---- coordinator processes ------------------------------------------------
namespace {

std::string exe_dir() {
  char buf[MAX_PATH]; GetModuleFileNameA(nullptr, buf, MAX_PATH);
  std::string p(buf); auto c = p.find_last_of('\\');
  return c == std::string::npos ? "." : p.substr(0, c);
}

std::uint16_t free_port() {
  pg_net_init();
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK); a.sin_port = 0;
  int len = static_cast<int>(sizeof(a));
  std::uint16_t port = 0;
  if (s != INVALID_SOCKET && ::bind(s, reinterpret_cast<sockaddr*>(&a), len) == 0 &&
      ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len) == 0) port = ntohs(a.sin_port);
  if (s != INVALID_SOCKET) ::closesocket(s);
  return port;
}

// A run-coordinator process owned by the test: stdin commands, stdout lines; stop() always waits.
class CoordProc {
 public:
  ~CoordProc() { stop(); }
  bool start() {
    // A coordinator that crashes must exit at once (no error-reporting dialog), so stop() returns.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    port_ = free_port();
    SECURITY_ATTRIBUTES sa{}; sa.nLength = sizeof(sa); sa.bInheritHandle = TRUE;
    HANDLE in_r = nullptr, in_w = nullptr, out_r = nullptr, out_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 0)) return false;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) { CloseHandle(in_r); CloseHandle(in_w); return false; }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = out_w;
    const std::string exe = exe_dir() + "\\powergovernor.exe";
    std::string cmdline = "\"" + exe + "\" run-coordinator --port " + std::to_string(port_);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessA(exe.c_str(), cmdline.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                   nullptr, &si, &pi);
    CloseHandle(in_r); CloseHandle(out_w);
    if (!ok) { CloseHandle(in_w); CloseHandle(out_r); return false; }
    CloseHandle(pi.hThread);
    proc_ = pi.hProcess; in_ = in_w; out_ = out_r;
    return line().rfind("READY", 0) == 0;
  }
  void send(const std::string& s) {
    DWORD w = 0;
    WriteFile(in_, s.data(), static_cast<DWORD>(s.size()), &w, nullptr);
  }
  // One stdout line; empty once the process has exited.
  std::string line() {
    std::string l; char c = 0; DWORD got = 0;
    while (ReadFile(out_, &c, 1, &got, nullptr) && got > 0) { if (c == '\n') break; if (c != '\r') l.push_back(c); }
    return l;
  }
  // The coordinator is alive and serving its control loop.
  bool alive() { send("snapshot\n"); return line().rfind("SNAPSHOT", 0) == 0; }
  void stop() {
    if (proc_) {
      if (in_) { send("quit\n"); CloseHandle(in_); in_ = nullptr; }
      WaitForSingleObject(proc_, INFINITE);
      CloseHandle(proc_); proc_ = nullptr;
    }
    if (in_) { CloseHandle(in_); in_ = nullptr; }
    if (out_) { CloseHandle(out_); out_ = nullptr; }
  }
  std::uint16_t port() const { return port_; }

 private:
  HANDLE proc_ = nullptr, in_ = nullptr, out_ = nullptr;
  std::uint16_t port_ = 0;
};

// One worker connection speaking the wire protocol directly.
class Conn {
 public:
  explicit Conn(std::uint16_t port) : s_(connect_socket("127.0.0.1", port)) {}
  ~Conn() { close_socket(s_); }
  bool open() const { return s_ != INVALID_SOCKET; }
  // Reply to a request: ok + message, or reply=false when the connection is gone.
  struct Reply { bool reply = false; bool ok = false; std::string msg; };
  Reply request(MsgType t, const std::vector<std::uint8_t>& payload) {
    Reply r;
    if (s_ == INVALID_SOCKET || !send_frame(s_, Frame{t, payload})) return r;
    Frame f;
    if (!recv_frame(s_, f)) return r;
    auto a = decode_ack(f);
    if (!a) return r;
    r.reply = true; r.ok = a->ok; r.msg = a->message;
    return r;
  }
  Reply hello(std::uint64_t worker, std::uint64_t boot) {
    RegisterMsg m; m.worker = WorkerId::from_raw(worker); m.boot = WorkerBootId::from_raw(boot);
    m.node = NodeId::from_raw(1); m.name = "regression";
    return request(MsgType::REGISTER, encode_register(m));
  }
  Reply observe(std::uint64_t worker, std::uint64_t boot, std::uint64_t gen, std::int64_t power_mw,
                std::int64_t ts_ns = 1000000) {
    PowerObsMsg m; m.worker = WorkerId::from_raw(worker); m.boot = WorkerBootId::from_raw(boot);
    m.epoch = CoordinatorEpoch::first(); m.accel = AcceleratorId::from_raw(1); m.device_gen = DeviceGeneration::first();
    m.obs_gen = ObservationGeneration::from_raw(gen); m.timestamp_ns = ts_ns; m.has_power = true; m.power_mw = power_mw;
    m.has_temp = true; m.temp_centi = 4000; m.provenance = 1; m.source = "regression";
    return request(MsgType::POWER_OBSERVATION, encode_power_obs(m));
  }
  Reply reserve(std::uint64_t boot, std::int64_t mw) {
    ReserveMsg m; m.budget = BudgetId::from_raw(1); m.requested_mw = mw;
    m.budget_gen = BudgetGeneration::first(); m.reservation_gen = ReservationGeneration::first();
    m.policy_gen = PolicyGeneration::first(); m.device_gen = DeviceGeneration::first();
    m.workload = WorkloadId::from_raw(1); m.cls = 1; m.scope = PowerDomainId::from_raw(1);
    m.epoch = CoordinatorEpoch::first(); m.boot = WorkerBootId::from_raw(boot);
    m.timestamp_ns = 1000000; m.validity_ns = 5000000000LL;
    return request(MsgType::RESERVE, encode_reserve(m));
  }

 private:
  SOCKET s_ = INVALID_SOCKET;
};

}  // namespace

namespace {
// A coordinator with budget 1 installed.
bool start_with_budget(CoordProc& co) {
  if (!co.start()) return false;
  co.send("install_budget 1 0 450 450\n");
  return co.line().find("BUDGET installed") != std::string::npos;
}
}  // namespace

// A worker incarnation superseded by a restart cannot register again and take authority back.
TEST(regression_proc_refuses_superseded_boot) {
  CoordProc co;
  CHECK(start_with_budget(co));
  Conn a(co.port()), a2(co.port());
  CHECK(a.hello(1, 1).ok);
  CHECK(a2.hello(1, 2).ok);          // worker 1 restarted with a fresh boot
  Conn z(co.port());
  const auto again = z.hello(1, 1);  // the prior incarnation registers again
  CHECK(!again.ok);
  const auto current = a2.reserve(2, 10000);
  CHECK(current.reply && current.ok);
  CHECK(co.alive());
  co.stop();
}

// Each message is fenced against the incarnation registered on its own connection: another
// worker's identity, or a boot value another worker happens to use, grants nothing.
TEST(regression_proc_fences_by_connection) {
  CoordProc co;
  CHECK(start_with_budget(co));
  Conn a(co.port()), a2(co.port()), c(co.port());
  CHECK(a.hello(1, 1).ok);
  CHECK(a2.hello(1, 2).ok);          // worker 1 restarted; connection a is the prior incarnation
  CHECK(c.hello(3, 1).ok);           // worker 3 uses boot value 1
  const auto stale_reserve = a.reserve(1, 10000);
  CHECK(stale_reserve.reply && !stale_reserve.ok);
  const auto claimed = a.observe(3, 1, 1, 100000);
  CHECK(claimed.reply && !claimed.ok);
  CHECK(c.reserve(1, 10000).ok);     // worker 3 itself is unaffected
  CHECK(co.alive());
  co.stop();
}

// A reconnect of the current incarnation cannot replay older observation generations.
TEST(regression_proc_keeps_observation_high_water_mark) {
  CoordProc co;
  CHECK(start_with_budget(co));
  {
    Conn a(co.port());
    CHECK(a.hello(1, 2).ok);
    CHECK(a.observe(1, 2, 5, 100000).ok);
  }
  Conn a3(co.port());
  CHECK(a3.hello(1, 2).ok);          // the same incarnation reconnects
  const auto replay = a3.observe(1, 2, 3, 100000);
  CHECK(replay.reply && !replay.ok);
  CHECK(a3.observe(1, 2, 6, 100000).ok);
  CHECK(co.alive());
  co.stop();
}

// Out-of-range values and out-of-order samples are rejected with an error; the coordinator keeps
// serving.
TEST(regression_proc_rejects_negative_reservation) {
  CoordProc co;
  CHECK(start_with_budget(co));
  Conn a(co.port());
  CHECK(a.hello(1, 1).ok);
  const auto neg = a.reserve(1, -1000);
  CHECK(neg.reply && !neg.ok);
  CHECK(co.alive());
  co.stop();
}

TEST(regression_proc_rejects_negative_power) {
  CoordProc co;
  CHECK(co.start());
  Conn a(co.port());
  CHECK(a.hello(1, 1).ok);
  const auto neg = a.observe(1, 1, 1, -5);
  CHECK(neg.reply && !neg.ok);
  CHECK(co.alive());
  co.stop();
}

TEST(regression_proc_rejects_out_of_order_sample) {
  CoordProc co;
  CHECK(co.start());
  Conn a(co.port()), b(co.port());
  CHECK(a.hello(1, 1).ok);
  CHECK(b.hello(2, 1).ok);
  CHECK(a.observe(1, 1, 1, 100000, 2000000).ok);
  const auto skewed = b.observe(2, 1, 1, 100000, 1000000);  // another worker's clock is behind
  CHECK(skewed.reply && !skewed.ok);
  CHECK(co.alive());
  co.stop();
}
