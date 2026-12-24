// Power Governor - distributed proof runtime (coordinator + worker over framed TCP).
// Both run as real OS processes; the CLI run-coordinator / run-worker subcommands wire them.
#ifndef _CRT_SECURE_NO_WARNINGS
#  define _CRT_SECURE_NO_WARNINGS
#endif
#include "powergovernor/governor.hpp"
#include "powergovernor/net.hpp"
#include "powergovernor/protocol.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace pgd {
using namespace pg;

struct WorkerCtx {
  WorkerId worker; WorkerBootId boot; NodeId node;
  AcceleratorId accel = AcceleratorId::from_raw(1);
  ObservationGeneration obs_gen = ObservationGeneration::first();
  CoordinatorEpoch epoch;
  SOCKET sock = INVALID_SOCKET;
};

inline bool read_line(const char* prompt, std::string& line) {
  (void)prompt;
  line.clear();
  int c;
  while ((c = std::getchar()) != EOF) {
    if (c == '\n') return true;
    line.push_back(static_cast<char>(c));
  }
  return !line.empty();
}

inline bool send_ack(SOCKET s, std::uint64_t id, bool ok, const std::string& msg) {
  AckMsg a; a.message_id = id; a.ok = ok; a.message = msg;
  return send_frame(s, Frame{MsgType::ACK, encode_ack(a)});
}

inline bool send_error(SOCKET s, std::uint64_t id, const std::string& msg) {
  AckMsg a; a.message_id = id; a.ok = false; a.message = "ERROR:" + msg;
  return send_frame(s, Frame{MsgType::ERROR, encode_ack(a)});
}

// --- worker-side ----------------------------------------------------
// Registers and then processes a script of commands from `cmds`; each response is
// prefixed to `out` so a test can assert on accepted/rejected actions.
bool worker_register(WorkerCtx& w, std::function<void(const std::string&)> emit) {
  RegisterMsg reg; reg.worker = w.worker; reg.boot = w.boot; reg.node = w.node; reg.name = "w";
  if (!send_frame(w.sock, Frame{MsgType::REGISTER, encode_register(reg)})) return false;
  Frame ack; if (!recv_frame(w.sock, ack)) return false;
  auto ra0 = decode_ack(ack);
  if (!ra0 || !ra0->ok) { emit("REGISTER rejected: " + (ra0 ? ra0->message : "malformed")); return false; }
  emit("REGISTER ok: " + ra0->message);
  try { w.epoch = CoordinatorEpoch::from_raw(std::stoull(ra0->message)); } catch (...) { w.epoch = CoordinatorEpoch::first(); }
  return true;
}

// Dispatch a single worker command. Returns false on "quit" or fatal connection loss.
bool worker_dispatch(WorkerCtx& w, const std::string& cmd, std::function<void(const std::string&)> emit) {
  if (cmd.rfind("quit", 0) == 0) return false;
  if (cmd.rfind("observe ", 0) == 0) {
    long mw, centi; if (std::sscanf(cmd.c_str(), "observe %ld %ld", &mw, &centi) != 2) { emit("observe: bad args"); return true; }
    PowerObsMsg m; m.worker = w.worker; m.boot = w.boot; m.epoch = w.epoch; m.accel = w.accel;
    m.device_gen = DeviceGeneration::first(); m.obs_gen = w.obs_gen; w.obs_gen = w.obs_gen.next();
    m.timestamp_ns = 1000000; m.has_power = true; m.power_mw = mw;
    m.has_temp = true; m.temp_centi = centi; m.has_util = true; m.utilization_bp = 5000;
    m.provenance = 1; m.source = "fake";
    if (!send_frame(w.sock, Frame{MsgType::POWER_OBSERVATION, encode_power_obs(m)})) { emit("observe: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("observe: connection closed"); return false; }
    auto ra = decode_ack(r); emit("observe -> " + (ra ? (ra->ok ? "ACCEPT" : ra->message) : "bad ack"));
  } else if (cmd.rfind("reserve ", 0) == 0) {
    unsigned long long budget; long mw; if (std::sscanf(cmd.c_str(), "reserve %llu %ld", &budget, &mw) != 2) { emit("reserve: bad args"); return true; }
    ReserveMsg m; m.budget = BudgetId::from_raw(budget); m.requested_mw = mw; m.requested_mj = 0;
    m.budget_gen = BudgetGeneration::first(); m.reservation_gen = ReservationGeneration::first();
    m.policy_gen = PolicyGeneration::first(); m.device_gen = DeviceGeneration::first();
    m.workload = WorkloadId::from_raw(w.worker.raw()); m.cls = 1; m.scope = PowerDomainId::from_raw(1);
    m.epoch = w.epoch; m.boot = w.boot; m.timestamp_ns = 1000000; m.validity_ns = 5000000000LL;
    if (!send_frame(w.sock, Frame{MsgType::RESERVE, encode_reserve(m)})) { emit("reserve: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("reserve: connection closed"); return false; }
    auto ra = decode_ack(r); emit("reserve -> " + (ra ? (ra->ok ? "ACCEPT:" + ra->message : ra->message) : "bad ack"));
  } else if (cmd.rfind("activate ", 0) == 0) {
    unsigned long long res, budget; long mw; if (std::sscanf(cmd.c_str(), "activate %llu %llu %ld", &res, &budget, &mw) != 3) { emit("activate: bad args"); return true; }
    BudgetActionMsg m; m.reservation = ReservationId::from_raw(res); m.budget = BudgetId::from_raw(budget); m.amount_mw = mw;
    m.budget_gen = BudgetGeneration::first(); m.epoch = w.epoch; m.boot = w.boot;
    if (!send_frame(w.sock, Frame{MsgType::ACTIVATE, encode_budget_action(m)})) { emit("activate: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("activate: connection closed"); return false; }
    auto ra = decode_ack(r); emit("activate -> " + (ra ? (ra->ok ? "ACCEPT" : ra->message) : "bad ack"));
  } else if (cmd.rfind("release ", 0) == 0) {
    unsigned long long res, budget; long mw; if (std::sscanf(cmd.c_str(), "release %llu %llu %ld", &res, &budget, &mw) != 3) { emit("release: bad args"); return true; }
    BudgetActionMsg m; m.reservation = ReservationId::from_raw(res); m.budget = BudgetId::from_raw(budget); m.amount_mw = mw;
    m.budget_gen = BudgetGeneration::first(); m.epoch = w.epoch; m.boot = w.boot;
    if (!send_frame(w.sock, Frame{MsgType::RELEASE, encode_budget_action(m)})) { emit("release: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("release: connection closed"); return false; }
    auto ra = decode_ack(r); emit("release -> " + (ra ? (ra->ok ? "ACCEPT" : ra->message) : "bad ack"));
  } else if (cmd.rfind("decision ", 0) == 0) {
    unsigned long long budget; long mw; if (std::sscanf(cmd.c_str(), "decision %llu %ld", &budget, &mw) != 2) { emit("decision: bad args"); return true; }
    ReserveMsg m; m.budget = BudgetId::from_raw(budget); m.requested_mw = mw; m.cls = 1;
    m.epoch = w.epoch; m.boot = w.boot; m.workload = WorkloadId::from_raw(w.worker.raw());
    if (!send_frame(w.sock, Frame{MsgType::DECISION_REQUEST, encode_reserve(m)})) { emit("decision: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("decision: connection closed"); return false; }
    auto ra = decode_ack(r); emit("decision -> " + (ra ? (ra->ok ? "ACCEPT:" + ra->message : ra->message) : "bad ack"));
  } else if (cmd.rfind("stale_observe ", 0) == 0) {
    unsigned long long epoch, boot; long mw;
    if (std::sscanf(cmd.c_str(), "stale_observe %llu %llu %ld", &epoch, &boot, &mw) != 3) { emit("stale_observe: bad args"); return true; }
    PowerObsMsg m; m.worker = w.worker; m.boot = WorkerBootId::from_raw(boot); m.epoch = CoordinatorEpoch::from_raw(epoch);
    m.accel = w.accel; m.device_gen = DeviceGeneration::first(); m.obs_gen = w.obs_gen; w.obs_gen = w.obs_gen.next();
    m.timestamp_ns = 1000000; m.has_power = true; m.power_mw = mw; m.has_temp = true; m.temp_centi = 3700;
    m.provenance = 1; m.source = "fake";
    if (!send_frame(w.sock, Frame{MsgType::POWER_OBSERVATION, encode_power_obs(m)})) { emit("stale_observe: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("stale_observe: connection closed"); return false; }
    auto ra = decode_ack(r); emit("stale_observe -> " + (ra ? (ra->ok ? "ACCEPT" : ra->message) : "bad ack"));
  } else if (cmd.rfind("stale_reserve ", 0) == 0) {
    unsigned long long epoch, boot, budget; long mw;
    if (std::sscanf(cmd.c_str(), "stale_reserve %llu %llu %llu %ld", &epoch, &boot, &budget, &mw) != 4) { emit("stale_reserve: bad args"); return true; }
    ReserveMsg m; m.budget = BudgetId::from_raw(budget); m.requested_mw = mw; m.requested_mj = 0;
    m.budget_gen = BudgetGeneration::first(); m.reservation_gen = ReservationGeneration::first();
    m.policy_gen = PolicyGeneration::first(); m.device_gen = DeviceGeneration::first();
    m.workload = WorkloadId::from_raw(w.worker.raw()); m.cls = 1; m.scope = PowerDomainId::from_raw(1);
    m.epoch = CoordinatorEpoch::from_raw(epoch); m.boot = WorkerBootId::from_raw(boot);
    m.timestamp_ns = 1000000; m.validity_ns = 5000000000LL;
    if (!send_frame(w.sock, Frame{MsgType::RESERVE, encode_reserve(m)})) { emit("stale_reserve: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("stale_reserve: connection closed"); return false; }
    auto ra = decode_ack(r); emit("stale_reserve -> " + (ra ? (ra->ok ? "ACCEPT:" + ra->message : ra->message) : "bad ack"));
  } else if (cmd.rfind("stale_release ", 0) == 0) {
    unsigned long long epoch, boot, res, budget; long mw;
    if (std::sscanf(cmd.c_str(), "stale_release %llu %llu %llu %llu %ld", &epoch, &boot, &res, &budget, &mw) != 5) { emit("stale_release: bad args"); return true; }
    BudgetActionMsg m; m.reservation = ReservationId::from_raw(res); m.budget = BudgetId::from_raw(budget); m.amount_mw = mw;
    m.budget_gen = BudgetGeneration::first(); m.epoch = CoordinatorEpoch::from_raw(epoch); m.boot = WorkerBootId::from_raw(boot);
    if (!send_frame(w.sock, Frame{MsgType::RELEASE, encode_budget_action(m)})) { emit("stale_release: closed"); return false; }
    Frame r; if (!recv_frame(w.sock, r)) { emit("stale_release: connection closed"); return false; }
    auto ra = decode_ack(r); emit("stale_release -> " + (ra ? (ra->ok ? "ACCEPT" : ra->message) : "bad ack"));
  } else { emit("unknown cmd"); }
  return true;
}

bool worker_run(const WorkerCtx& ctx0, const std::vector<std::string>& cmds,
                 std::function<void(const std::string&)> emit) {
  WorkerCtx w = ctx0;
  if (!worker_register(w, emit)) return false;
  for (const auto& cmd : cmds) {
    if (!worker_dispatch(w, cmd, emit)) break;
  }
  return true;
}
// --- coordinator-side ------------------------------------------------
struct CoordShared {
  Governor* gov;
  const Clock* clock;
  std::mutex mu;   // held from the fence to the effect, never while sending
  CoordinatorEpoch epoch;
  std::map<WorkerId, WorkerBootId> workers;
  // (worker, boot) pairs a restarted incarnation superseded; they never register again.
  std::set<std::pair<std::uint64_t, std::uint64_t>> retired;
  // Observation high-water mark per worker incarnation and epoch (a reconnect keeps it).
  std::map<std::tuple<std::uint64_t, std::uint64_t, std::uint64_t>, ObservationGeneration> obs_hwm;
  // Which incarnation made a reservation; nobody else activates or releases it.
  std::map<std::uint64_t, std::pair<std::uint64_t, std::uint64_t>> owner;
  // The accelerator a worker reports, and how far its samples have come (source time).
  std::map<WorkerId, AcceleratorId> accel;
  std::map<AcceleratorId, std::int64_t> sampled_at;
  std::atomic<bool> shutdown{false};
};

// Messages are fenced against the incarnation registered on their own connection.
inline bool fence_obs(const CoordShared& cs, WorkerId conn_worker, CoordinatorEpoch epoch, WorkerBootId boot,
                    ObservationGeneration og, WorkerId w, std::string& why) {
  if (epoch != cs.epoch) { why = "STALE_EPOCH"; return false; }
  if (w != conn_worker) { why = "WORKER_MISMATCH"; return false; }
  auto it = cs.workers.find(w);
  if (it == cs.workers.end() || it->second != boot) { why = "STALE_BOOT"; return false; }
  auto hi = cs.obs_hwm.find({w.raw(), boot.raw(), epoch.raw()});
  if (hi != cs.obs_hwm.end() && og <= hi->second) { why = "STALE_OBSERVATION"; return false; }
  return true;
}

inline bool fence_epoch_boot(const CoordShared& cs, WorkerId conn_worker, CoordinatorEpoch epoch, WorkerBootId boot,
                             std::string& why) {
  if (epoch != cs.epoch) { why = "STALE_EPOCH"; return false; }
  auto it = cs.workers.find(conn_worker);
  if (it == cs.workers.end() || it->second != boot) { why = "STALE_BOOT"; return false; }
  return true;
}

struct Reply { bool ok = false; std::uint64_t id = 0; std::string msg; bool plain = false; };   // plain: ACK also when !ok

// The effect of one message. Called with cs.mu held, so that nothing changes between the fence and
// the effect it allows.
inline Reply handle_message(CoordShared& cs, WorkerId conn_worker, const Frame& m) {
  const Timestamp now = cs.clock->now();
  std::string why;
  auto refuse = [](std::string msg, std::uint64_t id = 0) { return Reply{false, id, std::move(msg)}; };
  // Samples are ordered by their source and aged by our own clock: another host's clock says nothing
  // about how old they are here.
  auto observe = [&](const BackendSample& s, WorkerId w, WorkerBootId boot, AcceleratorId accel, ObservationGeneration og,
                     std::int64_t source_ns) {
    auto last = cs.sampled_at.find(accel);
    if (last != cs.sampled_at.end() && source_ns < last->second) return refuse("OUT_OF_ORDER", og.raw());
    cs.gov->observe_backend(s, now, accel);
    cs.obs_hwm[{w.raw(), boot.raw(), cs.epoch.raw()}] = og;
    cs.sampled_at[accel] = source_ns;
    cs.accel[w] = accel;
    return Reply{true, og.raw(), "accepted"};
  };
  switch (m.type) {
    case MsgType::POWER_OBSERVATION: {
      auto po = decode_power_obs(m);
      if (!po) return refuse("malformed observation");
      if (!fence_obs(cs, conn_worker, po->epoch, po->boot, po->obs_gen, po->worker, why)) return refuse(why, po->obs_gen.raw());
      BackendSample s;
      if (po->has_power) s.power = Watts(double(po->power_mw) / 1000.0);
      if (po->has_temp) s.temperature = Celsius(double(po->temp_centi) / 100.0);
      if (po->has_util) s.utilization = Utilization(double(po->utilization_bp) / 10000.0);
      if (!s.any_present()) return refuse("empty observation", po->obs_gen.raw());
      s.throttled = po->throttled; s.provenance = EnergyProvenance::REPORTED; s.source = "worker";
      return observe(s, po->worker, po->boot, po->accel, po->obs_gen, po->timestamp_ns);
    }
    case MsgType::THERMAL_OBSERVATION: {
      auto th = decode_thermal_obs(m);
      if (!th) return refuse("malformed thermal");
      if (!fence_obs(cs, conn_worker, th->epoch, th->boot, th->obs_gen, th->worker, why)) return refuse(why, th->obs_gen.raw());
      if (!th->has_temp) return refuse("empty observation", th->obs_gen.raw());
      BackendSample s;
      s.temperature = Celsius(double(th->temp_centi) / 100.0);
      s.provenance = EnergyProvenance::REPORTED; s.source = "worker";
      return observe(s, th->worker, th->boot, th->accel, th->obs_gen, th->timestamp_ns);
    }
    case MsgType::RESERVE: {
      auto rr = decode_reserve(m);
      if (!rr) return refuse("malformed reserve");
      if (!fence_epoch_boot(cs, conn_worker, rr->epoch, rr->boot, why)) return refuse(why);
      auto plan = cs.gov->plan_reservation(rr->workload, static_cast<WorkloadPowerClass>(rr->cls), rr->scope, rr->budget,
          Watts(double(rr->requested_mw)/1000.0), Joules(double(rr->requested_mj)/1000.0), rr->policy_gen, rr->device_gen,
          now, Duration::nanoseconds(rr->validity_ns));
      if (!plan.ok) return refuse("plan:" + plan.reason);
      auto res = cs.gov->reserve_reservation(plan.id, rr->budget_gen, now);
      if (!res.ok) {
        cs.gov->revoke_reservation(plan.id, now);   // a refused plan is not kept
        return refuse("reserve:" + res.reason);
      }
      cs.owner[plan.id.raw()] = {conn_worker.raw(), rr->boot.raw()};
      return Reply{true, rr->workload.raw(), std::to_string(plan.id.raw())};
    }
    case MsgType::ACTIVATE:
    case MsgType::RELEASE: {
      auto ba = decode_budget_action(m);
      if (!ba) return refuse("malformed action");
      if (!fence_epoch_boot(cs, conn_worker, ba->epoch, ba->boot, why)) return refuse(why);
      auto own = cs.owner.find(ba->reservation.raw());
      if (own == cs.owner.end() || own->second != std::pair(conn_worker.raw(), ba->boot.raw()))
        return refuse("NOT_OWNER", ba->reservation.raw());
      const bool release = m.type == MsgType::RELEASE;
      auto act = release ? cs.gov->release_reservation(ba->reservation, ba->budget_gen, now)
                         : cs.gov->activate_reservation(ba->reservation, ba->budget_gen, now);
      if (release && act.ok) cs.owner.erase(own);
      return Reply{act.ok, ba->reservation.raw(), act.reason, true};
    }
    case MsgType::DECISION_REQUEST: {
      auto dr = decode_reserve(m);
      if (!dr) return refuse("malformed decision");
      if (!fence_epoch_boot(cs, conn_worker, dr->epoch, dr->boot, why)) return refuse(why);
      auto accel = cs.accel.find(conn_worker);
      auto dec = cs.gov->decide_for(dr->budget, dr->workload, static_cast<WorkloadPowerClass>(dr->cls),
          Watts(double(dr->requested_mw)/1000.0), Joules(double(dr->requested_mj)/1000.0), 1.0, now,
          accel == cs.accel.end() ? AcceleratorId() : accel->second);
      return Reply{true, dr->workload.raw(), std::string(to_string(dec.verdict)) + " " + dec.digest};
    }
    case MsgType::SNAPSHOT_REQUEST:
      return Reply{true, 0, cs.gov->state_digest()};
    default:
      return refuse("unknown message");
  }
}

// Registers a worker incarnation. One restarted with a fresh boot supersedes the prior one for good
// and gives back what that one had reserved.
inline Reply register_worker(CoordShared& cs, const RegisterMsg& reg) {
  std::lock_guard<std::mutex> lk(cs.mu);
  if (!reg.worker.is_valid() || !reg.boot.is_valid()) return Reply{false, reg.worker.raw(), "INVALID_IDENTITY", true};
  if (cs.retired.count({reg.worker.raw(), reg.boot.raw()}) != 0) return Reply{false, reg.worker.raw(), "STALE_BOOT", true};
  auto cur = cs.workers.find(reg.worker);
  if (cur != cs.workers.end() && cur->second != reg.boot) {
    const std::pair<std::uint64_t, std::uint64_t> prior{reg.worker.raw(), cur->second.raw()};
    cs.retired.insert(prior);
    for (auto it = cs.owner.begin(); it != cs.owner.end();) {
      if (it->second != prior) { ++it; continue; }
      cs.gov->revoke_reservation(ReservationId::from_raw(it->first), cs.clock->now());
      it = cs.owner.erase(it);
    }
  }
  cs.workers[reg.worker] = reg.boot;
  // the current epoch lets the worker fence its own messages
  return Reply{true, reg.worker.raw(), std::to_string(cs.epoch.raw())};
}

inline void handle_worker(CoordShared& cs, SOCKET peer) {
  try {
    Frame f;
    if (!recv_frame(peer, f)) return;
    if (f.type != MsgType::REGISTER) { send_error(peer, 0, "expected REGISTER"); return; }
    auto reg = decode_register(f);
    if (!reg) { send_error(peer, 0, "malformed register"); return; }
    const Reply hello = register_worker(cs, *reg);
    if (!send_ack(peer, hello.id, hello.ok, hello.msg) || !hello.ok) return;

    while (!cs.shutdown.load()) {
      Frame m;
      if (!recv_frame(peer, m)) return;
      Reply r;
      // A value the typed model rejects (negative power, out-of-order sample, ...) fails the
      // message, never the coordinator.
      try {
        std::lock_guard<std::mutex> lk(cs.mu);
        r = handle_message(cs, reg->worker, m);
      } catch (const std::exception& ex) {
        r = Reply{false, 0, std::string("invalid message: ") + ex.what()};
      }
      if (!(r.ok || r.plain ? send_ack(peer, r.id, r.ok, r.msg) : send_error(peer, r.id, r.msg))) return;
    }
  } catch (const std::exception&) {
    // out of memory or the like: this connection ends, the others go on
  }
}

inline int coordinator_loop(std::uint16_t port, void (*emit)(const std::string&)) {
  pg_net_init();
  SystemClock clock; FakeBackend backend;
  GovernorConfig cfg; cfg.id = GovernorId::allocate(); cfg.node = NodeId::from_raw(1);
  cfg.boot = WorkerBootId::from_raw(1); cfg.epoch = CoordinatorEpoch::from_raw(1);
  Governor gov(clock, backend, cfg);
  CoordShared cs; cs.gov = &gov; cs.clock = &clock; cs.epoch = CoordinatorEpoch::from_raw(1);
  TcpListener listener;
  if (!listener.listen("127.0.0.1", port)) { if (emit) emit("LISTEN_FAIL"); return 1; }
  if (emit) emit("READY " + std::to_string(port));
  struct Peer { SOCKET sock; std::thread thread; std::atomic<bool> done{false}; };
  std::list<Peer> peers;   // touched by the accept thread only, until it has ended
  auto reap = [&peers] {
    for (auto it = peers.begin(); it != peers.end();) {
      if (!it->done.load()) { ++it; continue; }
      it->thread.join();
      close_socket(it->sock);
      it = peers.erase(it);
    }
  };
  // background accept thread
  std::thread accepter([&]() {
    while (!cs.shutdown.load()) {
      SOCKET peer;
      if (!listener.accept(peer)) {   // a peer that gave up while waiting is not the end of the service
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        continue;
      }
      reap();
      Peer& p = peers.emplace_back();
      p.sock = peer;
      p.thread = std::thread([&cs, &p] {
        handle_worker(cs, p.sock);
        ::shutdown(p.sock, SD_BOTH);   // the worker sees the end now
        p.done.store(true);
      });
    }
  });
  // control command loop on stdin
  std::string line;
  while (read_line(nullptr, line)) {
    try {
    if (line.rfind("install_budget ", 0) == 0) {
      unsigned long long id, parent; double hmax, soft;
      if (std::sscanf(line.c_str(), "install_budget %llu %llu %lf %lf", &id, &parent, &hmax, &soft) != 4) { if (emit) emit("BAD install_budget"); continue; }
      PowerBudget b; b.id = BudgetId::from_raw(id); b.generation = BudgetGeneration::first();
      b.domain = PowerDomainId::from_raw(1); b.parent = parent ? std::optional<BudgetId>(BudgetId::from_raw(parent)) : std::nullopt;
      b.hard_max = Watts(hmax); b.soft_target = Watts(soft); b.name = "budget";
      std::lock_guard<std::mutex> lk(cs.mu); bool ok = gov.install_budget(b); if (emit) emit(ok ? "BUDGET installed" : "BUDGET rejected");
    } else if (line.rfind("set_policy ", 0) == 0) {
      double cap; if (std::sscanf(line.c_str(), "set_policy %lf", &cap) != 1) { if (emit) emit("BAD set_policy"); continue; }
      PowerPolicy p = PowerPolicy::defaults(); p.device_hard_cap = Watts(cap); p.generation = gov.current_policy().generation.next();
      std::lock_guard<std::mutex> lk(cs.mu); bool ok = gov.install_policy(p); if (emit) emit(ok ? "POLICY installed" : "POLICY rejected");
    } else if (line.rfind("roll_epoch", 0) == 0) {
      std::lock_guard<std::mutex> lk(cs.mu); gov.roll_epoch(); cs.epoch = gov.epoch(); if (emit) emit("EPOCH " + std::to_string(cs.epoch.raw()));
    } else if (line.rfind("snapshot", 0) == 0) {
      std::lock_guard<std::mutex> lk(cs.mu); if (emit) emit("SNAPSHOT " + gov.state_digest());
    } else if (line.rfind("save ", 0) == 0) {
      std::string file = line.substr(5); bool ok = gov.save(file); if (emit) emit(ok ? "SAVED" : "SAVE_FAIL");
    } else if (line.rfind("quit", 0) == 0) { break; }
    else { if (emit) emit("unknown control"); }
    } catch (const std::exception& ex) {
      if (emit) emit(std::string("BAD control: ") + ex.what());   // a value out of range ends nothing
    }
  }
  cs.shutdown.store(true);
  listener.close(); if (accepter.joinable()) accepter.join();
  // The connection threads use what lives in this function.
  for (Peer& p : peers) { ::shutdown(p.sock, SD_BOTH); ::CancelIoEx(reinterpret_cast<HANDLE>(p.sock), nullptr); }
  for (Peer& p : peers) { p.thread.join(); close_socket(p.sock); }
  return 0;
}

inline void default_emit(const std::string& s) { std::printf("%s\n", s.c_str()); std::fflush(stdout); }

// A whole decimal number up to max; ends the program with a message otherwise.
inline std::uint64_t number_arg(const std::string& name, const std::string& text, std::uint64_t max) {
  std::uint64_t v = 0;
  auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), v);
  if (text.empty() || ec != std::errc() || end != text.data() + text.size() || v > max) {
    default_emit("ERROR " + name + " is not a number up to " + std::to_string(max) + ": " + text);
    std::exit(2);
  }
  return v;
}

// CLI entry: "run-worker --coordinator HOST:PORT --boot N --node N --worker N"
int run_worker_main(int argc, char** argv) {
  std::string host = "127.0.0.1";
  std::uint16_t port = 0;
  WorkerId wid = WorkerId::from_raw(1);
  WorkerBootId boot = WorkerBootId::from_raw(1);
  NodeId node = NodeId::from_raw(1);
  for (int i = 1; i < argc - 1; ++i) {
    std::string a = argv[i];
    if (a == "--coordinator") { std::string v = argv[++i]; auto c = v.find(':'); if (c != std::string::npos) { host = v.substr(0, c); port = static_cast<std::uint16_t>(number_arg(a, v.substr(c + 1), 65535)); } }
    else if (a == "--boot") { boot = WorkerBootId::from_raw(number_arg(a, argv[++i], UINT64_MAX)); }
    else if (a == "--node") { node = NodeId::from_raw(number_arg(a, argv[++i], UINT64_MAX)); }
    else if (a == "--worker") { wid = WorkerId::from_raw(number_arg(a, argv[++i], UINT64_MAX)); }
  }
  if (port == 0) { default_emit("ERROR no port"); return 1; }
  SOCKET s = connect_socket(host, port);
  if (s == INVALID_SOCKET) { default_emit("ERROR connect"); return 1; }
  WorkerCtx ctx; ctx.worker = wid; ctx.boot = boot; ctx.node = node; ctx.sock = s;
  if (!pgd::worker_register(ctx, default_emit)) { close_socket(s); return 1; }
  std::string line;
  while (pgd::read_line(nullptr, line)) {
    if (!line.empty() && !pgd::worker_dispatch(ctx, line, default_emit)) break;
  }
  close_socket(s);
  return 0;
}

// CLI entry: "run-coordinator --port N"
int run_coordinator_main(int argc, char** argv) {
  std::uint16_t port = 0;
  for (int i = 1; i < argc - 1; ++i) {
    if (std::string(argv[i]) == "--port") { port = static_cast<std::uint16_t>(number_arg("--port", argv[++i], 65535)); }
  }
  if (port == 0) { default_emit("ERROR no port"); return 1; }
  return coordinator_loop(port, default_emit);
}

}  // namespace pgd