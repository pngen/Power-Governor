// Power Governor - what budgets, policies, freshness, authority and recovery enforce. The last
// cases drive real powergovernor processes over the loopback interface.
#include "test_framework.hpp"
#include "powergovernor/governor.hpp"
#include "powergovernor/net.hpp"
#include "powergovernor/protocol.hpp"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>
using namespace pg;

namespace {

const BudgetGeneration BG = BudgetGeneration::first();
const DeviceGeneration DG = DeviceGeneration::first();
BudgetId bid(std::uint64_t v) { return BudgetId::from_raw(v); }

PowerBudget budget_of(std::uint64_t id, std::uint64_t parent, double hard_max, std::uint64_t gen = 1) {
  PowerBudget b;
  b.id = bid(id);
  b.generation = BudgetGeneration::from_raw(gen);
  b.domain = PowerDomainId::from_raw(1);
  if (parent) b.parent = bid(parent);
  b.hard_max = Watts(hard_max);
  b.name = "b" + std::to_string(id);
  return b;
}

PowerPolicy policy_of(std::uint64_t gen, double cap = 402.0) {
  PowerPolicy p = PowerPolicy::defaults();
  p.device_hard_cap = Watts(cap);
  p.generation = PolicyGeneration::from_raw(gen);
  return p;
}

// A governor at one second with one 400 W budget and fresh, cool telemetry.
struct Lab {
  TestClock clock{Timestamp::from_ns(1000000000LL)};
  FakeBackend backend;
  Governor gov;
  static GovernorConfig config(std::uint64_t boot, std::uint64_t epoch) {
    GovernorConfig c;
    c.id = GovernorId::allocate();
    c.node = NodeId::from_raw(1);
    c.boot = WorkerBootId::from_raw(boot);
    c.epoch = CoordinatorEpoch::from_raw(epoch);
    return c;
  }
  explicit Lab(PowerPolicy p = policy_of(1), std::uint64_t boot = 1, std::uint64_t epoch = 1)
      : gov(clock, backend, config(boot, epoch)) {
    CHECK(gov.install_policy(p));
    CHECK(gov.install_budget(budget_of(1, 0, 400.0)));
    backend.set_power(Watts(100.0));
    backend.set_temperature(Celsius(35.0));
    gov.poll(clock.now());
  }
  ReservationManager::Result plan(double watts, Duration validity = Duration::seconds(30), std::uint64_t policy_gen = 1) {
    return gov.plan_reservation(WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(1), bid(1),
                                Watts(watts), Joules(0), PolicyGeneration::from_raw(policy_gen), DG, clock.now(), validity);
  }
  DecisionVerdict ask(double watts, std::uint64_t workload = 1, WorkloadPowerClass cls = WorkloadPowerClass::THROUGHPUT,
                      std::uint64_t budget = 1) {
    return gov.decide_for(bid(budget), WorkloadId::from_raw(workload), cls, Watts(watts), Joules(0), 1.0, clock.now()).verdict;
  }
};

struct TempFile {
  std::string path;
  explicit TempFile(const char* tag) {
    static std::atomic<int> n{0};
    path = "pg_enforcement_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++n) + "_" + tag + ".bin";
  }
  ~TempFile() { std::remove(path.c_str()); }
};

DecisionInput input_of(double requested, double cap) {
  DecisionInput in;
  in.power_known = true;
  in.power_freshness = FreshnessState::CURRENT;
  in.policy_current = true;
  in.policy = PowerPolicy::defaults();
  in.rule = default_rule_for(WorkloadPowerClass::THROUGHPUT);
  in.hardware_cap = Watts(cap);
  in.requested_power = Watts(requested);
  return in;
}

// A record as the first schema wrote it: one budget, reservations that hold nothing yet, one meter.
std::vector<std::uint8_t> first_schema_record(const std::vector<std::uint64_t>& reservations, std::uint64_t epoch = 1) {
  BinWriter w;
  w.u64(epoch); w.u64(1); w.u64(1); w.u64(1); w.str("old");
  w.bool_(false); w.bool_(false); w.bool_(true); w.f64(402.0); w.bool_(false);
  w.u32(1);
  w.u64(1); w.u64(1); w.u64(1); w.u64(0); w.str("b1");
  w.f64(400.0); w.f64(0.0); w.f64(0.0); w.f64(0.0); w.i64(0); w.i64(500000000); w.i32(50); w.bool_(true);
  w.u32(static_cast<std::uint32_t>(reservations.size()));
  for (const std::uint64_t id : reservations) {
    w.u64(id); w.u64(1); w.u64(1); w.u8(1); w.f64(10.0); w.f64(0.0);
    w.u64(1); w.u64(1); w.u64(0); w.u64(1); w.u64(1);
    w.i64(1000000000); w.i64(30000000000LL); w.u8(0); w.f64(0.0); w.f64(0.0);
  }
  w.u32(1); w.u64(9); w.f64(12.5);
  PersistEnvelope e;
  e.schema = 1;
  e.blob = w.take();
  return encode_envelope(e);
}

}  // namespace

// ---- model ------------------------------------------------------------------

TEST(enforce_json_is_valid) {
  CHECK_EQ(json_escape("a\"b\\c\x01"), std::string("a\\\"b\\\\c\\u0001"));
  JsonWriter w;
  w.begin_object();
  w.raw_key("none"); w.begin_array(); w.end_array();
  w.raw_key("text"); w.value(std::string("x"));
  w.end_object();
  CHECK_EQ(w.str(), std::string("{\"none\":[],\"text\":\"x\"}"));
}

TEST(enforce_impossible_policy_is_refused) {
  Lab l;
  PowerPolicy p = policy_of(2);
  p.thermal_thresholds.constrained_reduction = 1.5;   // more power when hot
  CHECK(!l.gov.install_policy(p));
  p = policy_of(2);
  p.min_reserve_fraction = 2.0;
  CHECK(!l.gov.install_policy(p));
  p = policy_of(2);
  p.observation_stale = Duration::seconds(60);        // stale only after expired
  CHECK(!l.gov.install_policy(p));
  CHECK(l.gov.install_policy(policy_of(2)));
}

TEST(enforce_peak_is_of_the_window) {
  PowerWindow w(Duration::seconds(1));
  w.record(Timestamp::from_ns(1), Watts(500.0));
  for (int i = 1; i <= 5; ++i) w.record(Timestamp::from_ns(i * 1000000000LL), Watts(100.0));
  CHECK_NEAR(w.peak().value(), 100.0, 1e-9);
}

TEST(enforce_first_hot_sample_is_hot) {
  ThermalGovernor t;
  CHECK(t.observe(Celsius(30.0), Timestamp::from_ns(1)) == ThermalState::COOL);
  CHECK(t.observe(Celsius(90.0), Timestamp::from_ns(2)) == ThermalState::HOT);
  CHECK(t.observe(Celsius(90.0), Timestamp::from_ns(3)) == ThermalState::THERMALLY_CONSTRAINED);
}

TEST(enforce_minimum_reserve_is_held_back) {
  BudgetManager bm;
  PowerBudget b = budget_of(1, 0, 100.0);
  b.min_reserve = Watts(30.0);
  CHECK(bm.install(b));
  CHECK_NEAR(bm.available(b.id).value(), 70.0, 1e-9);
  CHECK(!bm.reserve(b.id, Watts(80.0), ReservationId::from_raw(1), BG));
  CHECK(bm.reserve(b.id, Watts(70.0), ReservationId::from_raw(1), BG));
}

TEST(enforce_informational_parent_does_not_bind) {
  BudgetManager bm;
  PowerBudget info = budget_of(1, 0, 10.0);
  info.authoritative = false;
  CHECK(bm.install(info));
  CHECK(bm.install(budget_of(2, 1, 100.0)));
  CHECK(bm.reserve(bid(2), Watts(50.0), ReservationId::from_raw(1), BG));
  CHECK(bm.accounting_consistent());
  CHECK_NEAR(bm.available(bid(2)).value(), 50.0, 1e-9);
}

TEST(enforce_root_binds_a_deep_hierarchy) {
  BudgetManager bm;
  CHECK(bm.install(budget_of(1, 0, 10.0)));
  for (std::uint64_t i = 2; i <= 80; ++i) CHECK(bm.install(budget_of(i, i - 1, 100.0)));
  CHECK(!bm.reserve(bid(80), Watts(50.0), ReservationId::from_raw(1), BG));
  CHECK_NEAR(bm.available(bid(80)).value(), 10.0, 1e-9);
}

TEST(enforce_reissued_budget_keeps_what_is_booked) {
  BudgetManager bm;
  CHECK(bm.install(budget_of(1, 0, 100.0)));
  CHECK(bm.install(budget_of(2, 0, 100.0)));
  CHECK(bm.install(budget_of(3, 1, 80.0)));
  CHECK(bm.reserve(bid(3), Watts(60.0), ReservationId::from_raw(1), BG));
  CHECK(!bm.install(budget_of(3, 1, 50.0, 2)));        // below what is booked
  CHECK(bm.install(budget_of(3, 2, 80.0, 2)));         // moves to another parent
  CHECK_NEAR(bm.reserved(bid(1)).value(), 0.0, 1e-9);
  CHECK_NEAR(bm.reserved(bid(2)).value(), 60.0, 1e-9);
  CHECK(bm.release(bid(3), Watts(60.0), ReservationId::from_raw(1), BudgetGeneration::from_raw(2)));
  CHECK_NEAR(bm.reserved(bid(2)).value(), 0.0, 1e-9);
  CHECK(!bm.install(budget_of(0, 0, 10.0)));
  CHECK(!bm.install(budget_of(4, 0, 10.0, 0)));
}

TEST(enforce_stored_quantities_are_rounded) {
  BinWriter w;
  w.f64(1.001);
  auto bytes = w.take();
  BinReader r(bytes);
  double v = 0.0;
  CHECK(r.f64(v));
  CHECK_NEAR(v, 1.001, 1e-9);
  CHECK_THROWS(w.f64(1.0e300));
}

// ---- reservations -------------------------------------------------------------

TEST(enforce_unknown_reservation_is_an_answer) {
  Lab l;
  const ReservationId none = ReservationId::from_raw(~0ull);
  CHECK(!l.gov.reserve_reservation(none, BG, l.clock.now()).ok);
  CHECK(!l.gov.activate_reservation(none, BG, l.clock.now()).ok);
  CHECK(!l.gov.release_reservation(none, BG, l.clock.now()).ok);
  CHECK(!l.plan(0.0).ok);
}

TEST(enforce_reservation_of_an_old_policy_goes_no_further) {
  Lab l;
  const auto p = l.plan(50.0);
  CHECK(l.gov.reserve_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(l.gov.install_policy(policy_of(2, 60.0)));
  CHECK(!l.gov.activate_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(!l.plan(50.0).ok);                             // planned under generation 1
  CHECK(l.gov.release_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(l.plan(50.0, Duration::seconds(30), 2).ok);
}

TEST(enforce_reservation_of_an_old_epoch_goes_no_further) {
  Lab l;
  const auto p = l.plan(50.0);
  CHECK(l.gov.reserve_reservation(p.id, BG, l.clock.now()).ok);
  l.gov.roll_epoch();
  CHECK(!l.gov.activate_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(l.gov.release_reservation(p.id, BG, l.clock.now()).ok);
}

TEST(enforce_expired_reservations_block_nobody) {
  Lab l;
  const auto p = l.plan(300.0, Duration::seconds(1));
  CHECK(l.gov.reserve_reservation(p.id, BG, l.clock.now()).ok);
  l.clock.advance(Duration::seconds(2));
  const auto q = l.plan(300.0);
  CHECK(l.gov.reserve_reservation(q.id, BG, l.clock.now()).ok);
  CHECK(l.gov.reservation_state(p.id) == ReservationState::EXPIRED);
  CHECK(l.gov.release_reservation(q.id, BG, l.clock.now()).ok);
  CHECK_NEAR(l.gov.budget_available(bid(1)).value(), 400.0, 1e-9);
}

TEST(enforce_finished_reservations_are_forgotten) {
  Lab l;
  ReservationId last;
  for (int i = 0; i < 3000; ++i) {
    const auto p = l.plan(10.0);
    CHECK(l.gov.reserve_reservation(p.id, BG, l.clock.now()).ok);
    CHECK(l.gov.release_reservation(p.id, BG, l.clock.now()).ok);
    last = p.id;
  }
  CHECK(l.gov.reservations_by_budget(bid(1)).size() < 1500);
  CHECK(l.gov.reservation_state(last) == ReservationState::RELEASED);
  CHECK(!l.gov.release_reservation(last, BG, l.clock.now()).ok);
}

TEST(enforce_history_tells_the_lifecycle) {
  Lab l;
  const auto p = l.plan(50.0);
  CHECK(l.gov.reserve_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(l.gov.activate_reservation(p.id, BG, l.clock.now()).ok);
  CHECK(l.gov.release_reservation(p.id, BG, l.clock.now()).ok);
  std::vector<ChangeKind> seen;
  for (const auto& e : l.gov.history().entries()) seen.push_back(e.kind);
  for (const ChangeKind k : {ChangeKind::RESERVATION_PLANNED, ChangeKind::RESERVATION_RESERVED,
                             ChangeKind::RESERVATION_ACTIVATED, ChangeKind::RESERVATION_RELEASED})
    CHECK(std::find(seen.begin(), seen.end(), k) != seen.end());
}

// ---- decisions ------------------------------------------------------------------

TEST(enforce_hold_ends_however_often_it_is_asked) {
  DecisionEngine e;
  TestClock t(Timestamp::from_ns(1000000000LL));
  CHECK(e.evaluate(input_of(150.0, 100.0), t.now()).verdict == DecisionVerdict::ALLOW_WITH_LIMIT);
  DecisionVerdict v = DecisionVerdict::UNKNOWN;
  for (int i = 0; i < 8; ++i) {
    t.advance(Duration::milliseconds(50));
    const Decision d = e.evaluate(input_of(150.0, 1000.0), t.now());
    v = d.verdict;
    if (i == 0) CHECK(v == DecisionVerdict::ALLOW_WITH_LIMIT && d.recommended_limit->value() == 100.0);
  }
  CHECK(v == DecisionVerdict::ALLOW);
}

TEST(enforce_one_workload_does_not_hold_another) {
  Lab l;
  CHECK(l.ask(1000.0, 1) == DecisionVerdict::ALLOW_WITH_LIMIT);
  CHECK(l.ask(100.0, 1) == DecisionVerdict::ALLOW_WITH_LIMIT);   // held
  CHECK(l.ask(100.0, 2) == DecisionVerdict::ALLOW);
}

TEST(enforce_digest_depends_on_the_decision_alone) {
  DecisionEngine a, b;
  const Timestamp t = Timestamp::from_ns(1000000000LL);
  const Decision first = a.evaluate(input_of(50.0, 100.0), t);
  const Decision second = a.evaluate(input_of(50.0, 100.0), t);
  CHECK_EQ(first.digest, b.evaluate(input_of(50.0, 100.0), t).digest);
  CHECK_EQ(first.digest, second.digest);
  CHECK(first.generation < second.generation);
  CHECK(first.digest != a.evaluate(input_of(150.0, 100.0), t).digest);
}

TEST(enforce_budget_that_is_not_installed_grants_nothing) {
  Lab l;
  CHECK(l.ask(100.0, 1, WorkloadPowerClass::THROUGHPUT, 99) == DecisionVerdict::REJECT);
}

TEST(enforce_class_share) {
  PowerPolicy p = policy_of(1);
  p.class_rules[WorkloadPowerClass::BATCH].max_power_share = Watts(80.0);
  Lab l(p);
  CHECK(l.ask(100.0, 1, WorkloadPowerClass::BATCH) == DecisionVerdict::ALLOW_WITH_LIMIT);
  CHECK(l.ask(100.0, 1, WorkloadPowerClass::THROUGHPUT) == DecisionVerdict::ALLOW);
}

TEST(enforce_energy_window) {
  PowerPolicy p = policy_of(1);
  p.energy_window.budget = Joules(100.0);
  p.energy_window.window = Duration::seconds(10);
  p.energy_window.enforce = true;
  Lab l(p);
  CHECK(l.ask(10.0) == DecisionVerdict::ALLOW);
  l.gov.account_energy(WorkloadId::from_raw(1), Joules(95.0), EnergyProvenance::MEASURED, l.clock.now());
  CHECK(l.ask(10.0) == DecisionVerdict::THROTTLE);
  CHECK(l.ask(1000.0) == DecisionVerdict::THROTTLE);   // a limit makes no room either
  l.clock.advance(Duration::seconds(11));
  l.gov.poll(l.clock.now());
  CHECK(l.ask(10.0) == DecisionVerdict::ALLOW);
}

TEST(enforce_burst_is_used_up_and_needs_an_eligible_class) {
  PowerPolicy p = policy_of(1);
  p.soft_target = Watts(100.0);
  p.burst_limits.enabled = true;
  p.burst_limits.allowance = Watts(50.0);
  p.burst_limits.window = Duration::seconds(1);
  Lab l(p);
  CHECK(l.ask(140.0, 1, WorkloadPowerClass::THROUGHPUT) == DecisionVerdict::ALLOW_WITH_LIMIT);
  CHECK(l.ask(140.0, 1, WorkloadPowerClass::LATENCY_CRITICAL) == DecisionVerdict::ALLOW);             // 40 of 50 J
  CHECK(l.ask(140.0, 1, WorkloadPowerClass::LATENCY_CRITICAL) == DecisionVerdict::ALLOW_WITH_LIMIT);
}

TEST(enforce_policy_thresholds_reach_the_device) {
  PowerPolicy p = policy_of(1);
  p.thermal_thresholds.warm_max = Celsius(65.0);
  p.thermal_thresholds.hot_max = Celsius(70.0);
  Lab l(p);
  l.backend.set_temperature(Celsius(72.0));
  l.gov.poll(l.clock.now());
  l.gov.poll(l.clock.now());
  CHECK(l.ask(50.0) == DecisionVerdict::THROTTLE);
}

TEST(enforce_old_temperature_is_no_evidence) {
  Lab l;
  BackendSample power_only;
  power_only.power = Watts(100.0);
  for (int i = 0; i < 4; ++i) {
    l.clock.advance(Duration::milliseconds(500));
    l.gov.observe_backend(power_only, l.clock.now());
  }
  CHECK(l.ask(50.0) == DecisionVerdict::REVALIDATION_REQUIRED);
}

TEST(enforce_devices_are_judged_apart) {
  Lab l;
  BackendSample hot, cool;
  hot.power = cool.power = Watts(100.0);
  hot.temperature = Celsius(95.0);
  cool.temperature = Celsius(35.0);
  const AcceleratorId a = AcceleratorId::from_raw(7), b = AcceleratorId::from_raw(8);
  for (int i = 0; i < 2; ++i) l.gov.observe_backend(hot, l.clock.now(), a);
  l.gov.observe_backend(cool, l.clock.now(), b);
  CHECK(l.gov.decide_for(bid(1), WorkloadId::from_raw(1), WorkloadPowerClass::BATCH, Watts(50.0), Joules(0), 1.0,
                         l.clock.now(), a).verdict == DecisionVerdict::THROTTLE);
  CHECK(l.gov.decide_for(bid(1), WorkloadId::from_raw(2), WorkloadPowerClass::BATCH, Watts(50.0), Joules(0), 1.0,
                         l.clock.now(), b).verdict == DecisionVerdict::ALLOW);
}

TEST(enforce_hardware_control_needs_permission) {
  Lab l;
  CHECK(l.gov.set_power_limit(Watts(100.0)) == ControlResult::PERMISSION_DENIED);
  CHECK(!l.backend.applied_limit());
  PowerPolicy p = policy_of(2);
  p.hardware_controls.set_power_limit = true;
  CHECK(l.gov.install_policy(p));
  CHECK(l.gov.set_power_limit(Watts(500.0)) == ControlResult::NOT_APPLIED);   // above the policy's device cap
  CHECK(l.gov.set_power_limit(Watts(100.0)) == ControlResult::APPLIED);
}

// ---- recovery -------------------------------------------------------------------

TEST(enforce_the_whole_policy_survives) {
  TempFile f("policy");
  PowerPolicy p = policy_of(3);
  p.thermal_thresholds.hot_max = Celsius(79.0);
  p.energy_window = EnergyWindow{Joules(100.5), Duration::seconds(5), true};
  p.burst_limits.enabled = true;
  p.hardware_controls.set_power_limit = true;
  p.min_reserve_fraction = 0.12345;
  p.observation_expired = Duration::seconds(20);
  p.class_rules[WorkloadPowerClass::BATCH].max_power_share = Watts(33.0);
  Lab l(p);
  l.gov.add_domain(PowerDomainId::from_raw(9), PowerDomainType::NODE, std::nullopt, "node", true);
  l.gov.add_domain(PowerDomainId::from_raw(4), PowerDomainType::ACCELERATOR, PowerDomainId::from_raw(9), "gpu");
  CHECK(l.gov.save(f.path));
  Lab r;
  CHECK(r.gov.load(f.path));
  CHECK(r.gov.current_policy() == p);
  CHECK(r.gov.current_policy().thermal_thresholds.hot_max.value() == 79.0);
  CHECK(r.gov.current_policy().class_rules.at(WorkloadPowerClass::BATCH).max_power_share.has_value());
  CHECK(r.gov.has_domain(PowerDomainId::from_raw(4)));
  CHECK_EQ(r.gov.state_digest(), l.gov.state_digest());
}

TEST(enforce_energy_keeps_its_provenance) {
  TempFile f("energy");
  Lab l, r;
  l.gov.account_energy(WorkloadId::from_raw(1), Joules(5.0), EnergyProvenance::MEASURED, l.clock.now());
  l.gov.account_energy(WorkloadId::from_raw(2), Joules(3.0), EnergyProvenance::ESTIMATED, l.clock.now());
  CHECK(l.gov.save(f.path));
  CHECK(r.gov.load(f.path));
  CHECK_NEAR(r.gov.total_energy().value(), 8.0, 1e-9);
  CHECK_NEAR(r.gov.energy_by(EnergyProvenance::MEASURED).value(), 5.0, 1e-9);
}

TEST(enforce_recovered_ids_are_not_given_out_again) {
  TempFile f("ids");
  Lab l;
  const std::uint64_t next = l.plan(1.0).id.raw() + 1;
  std::string err;
  CHECK(persist_write(f.path, first_schema_record({next, next + 1, next + 2}), err));
  CHECK(l.gov.load(f.path));
  for (int i = 0; i < 4; ++i) CHECK(l.plan(1.0).ok);
}

TEST(enforce_record_of_the_first_schema_loads) {
  TempFile f("v1");
  std::string err;
  CHECK(persist_write(f.path, first_schema_record({}), err));
  Lab l;
  CHECK(l.gov.load(f.path));
  CHECK_NEAR(l.gov.budget_available(bid(1)).value(), 400.0, 1e-9);
}

TEST(enforce_recovery_takes_no_authority_back) {
  TempFile f("authority");
  Lab old;
  CHECK(old.gov.save(f.path));
  Lab restarted(policy_of(1), 2, 5);
  CHECK(restarted.gov.load(f.path));
  const auto p = restarted.plan(1.0);
  CHECK(restarted.gov.reservation(p.id).authority.boot == WorkerBootId::from_raw(2));
  CHECK(restarted.gov.reservation(p.id).authority.epoch == CoordinatorEpoch::from_raw(5));
}

TEST(enforce_equal_states_have_equal_digests) {
  const PowerPolicy p = policy_of(1);
  Lab a(p), b(p);
  for (std::uint64_t i = 2; i <= 60; ++i) CHECK(a.gov.install_budget(budget_of(i, 1, 100.0)));
  for (std::uint64_t i = 60; i >= 2; --i) CHECK(b.gov.install_budget(budget_of(i, 1, 100.0)));
  for (std::uint64_t i = 1; i <= 60; ++i) a.gov.account_energy(WorkloadId::from_raw(i), Joules(1.0), EnergyProvenance::MEASURED, a.clock.now());
  for (std::uint64_t i = 60; i >= 1; --i) b.gov.account_energy(WorkloadId::from_raw(i), Joules(1.0), EnergyProvenance::MEASURED, b.clock.now());
  CHECK_EQ(a.gov.state_digest(), b.gov.state_digest());
}

TEST(enforce_state_that_cannot_be_loaded_is_not_saved) {
  TempFile f("orphan");
  Lab l;
  CHECK(l.gov.install_budget(budget_of(5, 77, 10.0)));   // its parent is not there yet
  CHECK(!l.gov.save(f.path));
  CHECK(l.gov.install_budget(budget_of(77, 0, 10.0)));
  CHECK(l.gov.save(f.path));
}

TEST(enforce_concurrent_saves_are_complete) {
  TempFile f("concurrent");
  Lab l, r;
  for (std::uint64_t i = 2; i <= 300; ++i) CHECK(l.gov.install_budget(budget_of(i, 1, 100.0)));
  std::atomic<int> refused{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 6; ++t)
    threads.emplace_back([&] { for (int i = 0; i < 15; ++i) if (!l.gov.save(f.path)) ++refused; });
  for (auto& t : threads) t.join();
  CHECK(refused.load() == 0);
  CHECK(r.gov.load(f.path));
}

// ---- processes --------------------------------------------------------------------
namespace {

std::string cli_path() {
  char buf[MAX_PATH];
  GetModuleFileNameA(nullptr, buf, MAX_PATH);
  const std::string p(buf);
  return p.substr(0, p.find_last_of('\\')) + "\\powergovernor.exe";
}

struct Child {
  HANDLE process = nullptr, in = nullptr, out = nullptr;
  explicit Child(const std::string& args) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r = nullptr, out_w = nullptr;
    CHECK(CreatePipe(&in_r, &in, &sa, 0) && CreatePipe(&out, &out_w, &sa, 0));
    SetHandleInformation(in, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out, HANDLE_FLAG_INHERIT, 0);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = si.hStdError = out_w;
    PROCESS_INFORMATION pi{};
    std::string cmd = "\"" + cli_path() + "\" " + args;
    const BOOL ok = CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    CHECK(ok);
    CloseHandle(pi.hThread);
    process = pi.hProcess;
  }
  ~Child() { finish(); }
  std::string line() {
    std::string l;
    char c = 0;
    DWORD n = 0;
    while (ReadFile(out, &c, 1, &n, nullptr) && n > 0 && c != '\n') if (c != '\r') l.push_back(c);
    return l;
  }
  std::string tell(const std::string& s) {
    DWORD n = 0;
    WriteFile(in, (s + "\n").data(), static_cast<DWORD>(s.size() + 1), &n, nullptr);
    return line();
  }
  int finish() {
    if (in) { DWORD n = 0; WriteFile(in, "quit\n", 5, &n, nullptr); CloseHandle(in); in = nullptr; }
    DWORD code = 0;
    if (process) {
      while (!line().empty()) {}
      WaitForSingleObject(process, INFINITE);
      GetExitCodeProcess(process, &code);
      CloseHandle(process);
      process = nullptr;
    }
    if (out) { CloseHandle(out); out = nullptr; }
    return static_cast<int>(code);
  }
};

int run_cli(const std::string& args) { return Child(args).finish(); }

std::uint16_t unused_port() {
  pg_net_init();
  SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int len = static_cast<int>(sizeof(a));
  ::bind(s, reinterpret_cast<sockaddr*>(&a), len);
  ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
  ::closesocket(s);
  return ntohs(a.sin_port);
}

struct Service {
  std::uint16_t port = unused_port();
  Child process{"run-coordinator --port " + std::to_string(port)};
  Service() {
    CHECK(process.line().rfind("READY", 0) == 0);
    CHECK(process.tell("install_budget 1 0 450 0").find("installed") != std::string::npos);
  }
  bool alive() { return process.tell("snapshot").rfind("SNAPSHOT", 0) == 0; }
};

struct Worker {
  SOCKET s;
  WorkerId id;
  WorkerBootId boot;
  std::uint64_t gen = 0;
  Worker(const Service& c, std::uint64_t worker, std::uint64_t b)
      : s(connect_socket("127.0.0.1", c.port)), id(WorkerId::from_raw(worker)), boot(WorkerBootId::from_raw(b)) {
    RegisterMsg m;
    m.worker = id;
    m.boot = boot;
    m.node = NodeId::from_raw(1);
    m.name = "enforcement";
    CHECK(request(MsgType::REGISTER, encode_register(m)).ok);
  }
  ~Worker() { close_socket(s); }
  AckMsg request(MsgType t, const std::vector<std::uint8_t>& payload) {
    Frame f;
    CHECK(send_frame(s, Frame{t, payload}) && recv_frame(s, f));
    auto a = decode_ack(f);
    CHECK(a.has_value());
    return *a;
  }
  bool observe(std::uint64_t g) {
    PowerObsMsg m;
    m.worker = id;
    m.boot = boot;
    m.epoch = CoordinatorEpoch::first();
    m.accel = AcceleratorId::from_raw(3);
    m.device_gen = DG;
    m.obs_gen = ObservationGeneration::from_raw(gen = g);
    m.timestamp_ns = 1000000;
    m.has_power = true;
    m.power_mw = 100000;
    m.has_temp = true;
    m.temp_centi = 3500;
    m.provenance = 1;
    return request(MsgType::POWER_OBSERVATION, encode_power_obs(m)).ok;
  }
  bool observe_temperature(std::uint64_t g, int centi) {
    ThermalObsMsg m;
    m.worker = id;
    m.boot = boot;
    m.epoch = CoordinatorEpoch::first();
    m.accel = AcceleratorId::from_raw(3);
    m.obs_gen = ObservationGeneration::from_raw(g);
    m.timestamp_ns = 1000000;
    m.has_temp = true;
    m.temp_centi = centi;
    return request(MsgType::THERMAL_OBSERVATION, encode_thermal_obs(m)).ok;
  }
  ReserveMsg reserve_msg(std::int64_t mw) const {
    ReserveMsg m;
    m.budget = bid(1);
    m.requested_mw = mw;
    m.budget_gen = BG;
    m.reservation_gen = ReservationGeneration::first();
    m.policy_gen = PolicyGeneration::first();
    m.device_gen = DG;
    m.workload = WorkloadId::from_raw(id.raw());
    m.cls = 1;
    m.scope = PowerDomainId::from_raw(1);
    m.epoch = CoordinatorEpoch::first();
    m.boot = boot;
    m.validity_ns = 60000000000LL;
    return m;
  }
  AckMsg reserve(std::int64_t mw) { return request(MsgType::RESERVE, encode_reserve(reserve_msg(mw))); }
  std::string decision(std::int64_t mw) {
    const std::string msg = request(MsgType::DECISION_REQUEST, encode_reserve(reserve_msg(mw))).message;
    return msg.substr(0, msg.find(' '));
  }
  bool act(MsgType t, const std::string& reservation) {
    BudgetActionMsg m;
    m.reservation = ReservationId::from_raw(std::stoull(reservation));
    m.budget = bid(1);
    m.budget_gen = BG;
    m.epoch = CoordinatorEpoch::first();
    m.boot = boot;
    return request(t, encode_budget_action(m)).ok;
  }
};

}  // namespace

TEST(enforce_proc_reservations_belong_to_their_worker) {
  Service c;
  Worker a(c, 1, 1), b(c, 2, 1);
  const AckMsg r = a.reserve(100000);
  CHECK(r.ok);
  CHECK(!b.act(MsgType::ACTIVATE, r.message));
  CHECK(!b.act(MsgType::RELEASE, r.message));
  CHECK(a.act(MsgType::ACTIVATE, r.message));
  CHECK(a.act(MsgType::RELEASE, r.message));
}

TEST(enforce_proc_replaced_worker_gives_its_power_back) {
  Service c;
  Worker before(c, 1, 1);
  CHECK(before.reserve(400000).ok);
  Worker after(c, 1, 2);
  CHECK(after.reserve(400000).ok);
}

TEST(enforce_proc_telemetry_ages) {
  Service c;
  Worker a(c, 1, 1);
  CHECK(a.observe(1));
  CHECK_EQ(a.decision(50000), std::string("ALLOW"));
  std::this_thread::sleep_for(std::chrono::milliseconds(1300));   // stale after one second
  CHECK_EQ(a.decision(50000), std::string("REVALIDATION_REQUIRED"));
}

TEST(enforce_proc_temperatures_count) {
  Service c;
  Worker a(c, 1, 1);
  CHECK(a.observe(1));
  CHECK(a.observe_temperature(2, 9500));
  CHECK(a.observe_temperature(3, 9500));
  CHECK_EQ(a.decision(50000), std::string("THROTTLE"));
}

TEST(enforce_proc_repeated_observation_is_refused) {
  Service c;
  Worker a(c, 1, 1);
  CHECK(a.observe(1));
  CHECK(!a.observe(1));
  CHECK(a.observe(2));
}

TEST(enforce_proc_operator_input) {
  Service c;
  CHECK(c.process.tell("install_budget 5 0 -5 5").find("installed") == std::string::npos);
  CHECK(c.alive());
  CHECK(c.process.tell("set_policy 300").find("installed") != std::string::npos);
  CHECK(c.process.tell("set_policy 200").find("installed") != std::string::npos);
  CHECK(c.process.finish() == 0);
}

TEST(enforce_proc_port_is_exclusive) {
  TcpListener first, second;
  const std::uint16_t port = unused_port();
  CHECK(first.listen("127.0.0.1", port));
  const bool shared = second.listen("127.0.0.1", port);
  first.close();
  second.close();
  CHECK(!shared);
  CHECK(!second.listen("not an address", port));
}

TEST(enforce_cli_exit_codes) {
  TempFile f("cli");
  CHECK(run_cli("recover no_such_file.bin") == 1);
  CHECK(run_cli("decision 100") == 0);
  CHECK(run_cli("decision -5") == 2);
  CHECK(run_cli("run-worker --coordinator 127.0.0.1:x") == 2);
  Child reserved("reserve 2 100 " + f.path);
  const std::string line = reserved.line();
  CHECK(reserved.finish() == 0);
  const std::string id = std::to_string(std::stoull(line.substr(line.find("reservation ") + 12)));
  CHECK(run_cli("reserve 2 350 " + f.path) == 1);   // 402 W in all
  CHECK(run_cli("release " + id + " " + f.path) == 0);
  CHECK(run_cli("release " + id + " " + f.path) == 1);
}
