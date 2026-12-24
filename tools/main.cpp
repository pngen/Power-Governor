// Power Governor CLI.
#include "powergovernor/governor.hpp"
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>

namespace pgd { int run_worker_main(int, char**); int run_coordinator_main(int, char**); }

using namespace pg;

static void usage() {
  std::printf("usage: powergovernor <command> [args]\n");
  std::printf("commands: devices power thermal policy budgets reserve release decision explain\n");
  std::printf("         energy efficiency burst history snapshot save recover benchmark\n");
  std::printf("         run-worker run-coordinator version team\n");
}

namespace {
template <class T>
bool parse(const char* text, T& out) {
  const char* end = text + std::strlen(text);
  auto [p, ec] = std::from_chars(text, end, out);
  return ec == std::errc() && p == end && p != text;
}
int bad(const char* what) { std::printf("error: %s\n", what); return 2; }

// reserve and release work on a saved state, so that one call can release what another reserved.
int change_reservation(bool reserve, int argc, char** argv, Governor& gov, Timestamp now) {
  const char* file = argc > 4 ? argv[4] : reserve ? "state.bin" : argc > 3 ? argv[3] : "state.bin";
  std::error_code ec;
  if (std::filesystem::exists(file, ec) ? !gov.load(file) : !reserve) return bad("the state file cannot be read");
  if (reserve) {
    std::uint64_t budget = 0; double watts = 0.0;
    if (argc < 4 || !parse(argv[2], budget) || !parse(argv[3], watts) || !(watts > 0.0)) return bad("usage: reserve <budget> <watts> [state-file]");
    const BudgetId b = BudgetId::from_raw(budget);
    auto p = gov.plan_reservation(WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT, PowerDomainId::from_raw(1), b,
                                  Watts(watts), Joules(0), gov.current_policy().generation, DeviceGeneration::first(), now,
                                  Duration::seconds(3600));
    auto r = p.ok ? gov.reserve_reservation(p.id, BudgetGeneration::first(), now) : p;
    if (!r.ok) { std::printf("reserve -> refused: %s\n", r.reason.c_str()); return 1; }
    if (!gov.save(file)) return bad("the state file cannot be written");
    std::printf("reserve -> reservation %s, %.3f W left on budget %s\n", p.id.to_string().c_str(),
                gov.budget_available(b).value(), b.to_string().c_str());
    return 0;
  }
  std::uint64_t id = 0;
  if (argc < 3 || !parse(argv[2], id)) return bad("usage: release <reservation> [state-file]");
  auto r = gov.revoke_reservation(ReservationId::from_raw(id), now);
  if (!r.ok) { std::printf("release -> refused: %s\n", r.reason.c_str()); return 1; }
  if (!gov.save(file)) return bad("the state file cannot be written");
  std::printf("release -> ok\n");
  return 0;
}
}  // namespace

int main(int argc, char** argv) try {
  if (argc < 2) { usage(); return 1; }
  const std::string cmd = argv[1];

  if (cmd == "run-coordinator") return pgd::run_coordinator_main(argc, argv);
  if (cmd == "run-worker") return pgd::run_worker_main(argc, argv);
  if (cmd == "version") { std::printf("Power Governor 1.0.0\n"); return 0; }
  if (cmd == "team") { std::printf("Summon Software Labs\n"); return 0; }

  // In-process demo commands use a synthetic fake backend by default.
  TestClock clock(Timestamp::from_ns(1000000000LL));
  FakeBackend backend;
  GovernorConfig cfg; cfg.id = GovernorId::allocate(); cfg.node = NodeId::from_raw(1);
  cfg.boot = WorkerBootId::from_raw(1); cfg.epoch = CoordinatorEpoch::first();
  Governor gov(clock, backend, cfg);
  PowerPolicy pol = PowerPolicy::defaults(); pol.device_hard_cap = Watts(402.0);
  pol.fleet_hard_cap = Watts(5000.0); pol.generation = PolicyGeneration::first();
  if (!gov.install_policy(pol)) { std::printf("error: policy install failed\n"); return 1; }
  PowerBudget node; node.id = BudgetId::from_raw(1); node.generation = BudgetGeneration::first();
  node.domain = PowerDomainId::from_raw(1); node.hard_max = Watts(450.0); node.name = "node-budget";
  gov.install_budget(node);
  PowerBudget acc; acc.id = BudgetId::from_raw(2); acc.generation = BudgetGeneration::first();
  acc.domain = PowerDomainId::from_raw(2); acc.parent = node.id; acc.hard_max = Watts(402.0); acc.name = "acc-budget";
  gov.install_budget(acc);

  backend.set_power(Watts(92.0)); backend.set_temperature(Celsius(37.0));
  backend.set_utilization(Utilization(0.13));
  if (cmd == "power" || cmd == "thermal" || cmd == "snapshot" || cmd == "decision" || cmd == "explain")
    gov.poll(clock.now());

  if (cmd == "reserve" || cmd == "release") return change_reservation(cmd == "reserve", argc, argv, gov, clock.now());
  if (cmd == "devices") {
    auto caps = backend.capabilities();
    std::printf("device: synthetic (backend \"%s\", no hardware behind it)\n", backend.name().c_str());
    std::printf("power_observe=%s power_control=%s temperature=%s utilization=%s\n",
      std::string(to_string(caps.power_observe)).c_str(), std::string(to_string(caps.power_control)).c_str(),
      std::string(to_string(caps.temperature)).c_str(), std::string(to_string(caps.utilization)).c_str());
    return 0;
  } else if (cmd == "power") {
    auto s = backend.sample();
    if (s.power) std::printf("power: %.1f W\n", s.power->value());
    std::printf("total energy: %.3f J\n", gov.total_energy().value());
    return 0;
  } else if (cmd == "thermal") {
    auto s = backend.sample();
    if (s.temperature) std::printf("thermal: %.1f C (synthetic)\n", s.temperature->value());
    return 0;
  } else if (cmd == "policy") {
    const auto& p = gov.current_policy();
    std::printf("policy gen=%s device_cap=%s\n", p.generation.to_string().c_str(),
      p.device_hard_cap ? p.device_hard_cap->to_string().c_str() : "none");
    return 0;
  } else if (cmd == "budgets") {
    std::printf("budget 1 node-budget hard_max=450W\n");
    std::printf("budget 2 acc-budget hard_max=402W (parent=1)\n");
    return 0;
  } else if (cmd == "decision") {
    double watts = 250.0;
    if (argc > 2 && (!parse(argv[2], watts) || !(watts >= 0.0))) return bad("usage: decision [watts]");
    const Watts req(watts);
    Decision d = gov.decide_for(BudgetId::from_raw(2), WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT, req, Joules(0), 1.0, clock.now());
    std::printf("decision: %s\n", std::string(to_string(d.verdict)).c_str());
    std::printf("json: %s\n", d.json.c_str());
    std::printf("digest: %s\n", d.digest.c_str());
    return 0;
  } else if (cmd == "explain") {
    Decision d = gov.decide_for(BudgetId::from_raw(2), WorkloadId::from_raw(1), WorkloadPowerClass::THROUGHPUT, Watts(250.0), Joules(0), 1.0, clock.now());
    std::printf("why: %s\n", d.explanation.why.c_str());
    std::printf("what_would_change: %s\n", d.explanation.what_would_change.c_str());
    std::printf("binding_kind: %s\n", d.explanation.binding_kind.c_str());
    return 0;
  } else if (cmd == "energy") {
    std::printf("energy total: %.3f J\n", gov.total_energy().value());
    return 0;
  } else if (cmd == "efficiency") {
    std::printf("efficiency: Joules/request not available without a work counter\n");
    return 0;
  } else if (cmd == "burst") {
    std::printf("burst: disabled by default policy\n");
    return 0;
  } else if (cmd == "history") {
    for (const auto& e : gov.history().entries()) {
      std::printf("%zu %s %s\n", e.seq, std::string(to_string(e.kind)).c_str(), e.message.c_str());
    }
    return 0;
  } else if (cmd == "snapshot") {
    std::printf("state digest: %s\n", gov.state_digest().c_str());
    return 0;
  } else if (cmd == "save") {
    const char* file = argc > 2 ? argv[2] : "state.bin";
    const bool ok = gov.save(file);
    std::printf("save %s -> %s\n", file, ok ? "ok" : "failed");
    return ok ? 0 : 1;
  } else if (cmd == "recover") {
    const char* file = argc > 2 ? argv[2] : "state.bin";
    const bool ok = gov.load(file);
    std::printf("recover %s -> %s\n", file, ok ? "ok" : "failed");
    return ok ? 0 : 1;
  } else if (cmd == "benchmark") {
    std::printf("run: powergovernor_bench (see benchmarks/)\n");
    return 0;
  } else { usage(); return 1; }
} catch (const std::exception& ex) {
  std::printf("error: %s\n", ex.what());
  return 2;
}
