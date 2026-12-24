// Power Governor - the orchestrator.
//
// The Governor binds a backend, a domain tree, a policy, hierarchical budgets, transactional
// reservations, energy/thermal/burst accounting, and the deterministic decision engine into one
// thread-safe runtime. It makes explicit, bounded, explainable power decisions and fences
// distributed state through an authority gate.
//
// Locking: a single std::shared_mutex guards the mutable governance state. Backend sampling,
// hardware control, and filesystem/persistence work are performed outside the lock; only fast
// in-memory state transitions and decision evaluation hold it. This means no global/lock is ever
// held across a CUDA, NVML, socket, callback, or durable-write call.
#pragma once
#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include "authority.hpp"
#include "backend.hpp"
#include "budget.hpp"
#include "burst.hpp"
#include "change_history.hpp"
#include "clock.hpp"
#include "decision_engine.hpp"
#include "energy.hpp"
#include "freshness.hpp"
#include "index.hpp"
#include "perf_state.hpp"
#include "persistence.hpp"
#include "policy.hpp"
#include "power_domain.hpp"
#include "reservation.hpp"
#include "thermal.hpp"
#include "units.hpp"
#include "util.hpp"
#include "workload_class.hpp"

namespace pg {

struct GovernorConfig {
  GovernorId id;
  NodeId node;
  WorkerBootId boot;
  CoordinatorEpoch epoch;
};

// Per-device live governance state.
struct DeviceState {
  AcceleratorId accel;
  BackendCapabilities caps;

  // Latest accepted observation.
  std::optional<BackendSample> latest;
  Timestamp last_observed;                 // when the latest sample was accepted
  ObservationGeneration obs_gen;           // advances on each accepted observation

  DeviceGeneration device_gen;
  PowerWindow power_window = PowerWindow(Duration::seconds(2));
  EnergyMeter meter;
  ThermalGovernor thermal;
  BurstBudget burst;
  PerformanceStateSet perf;
  std::optional<Watts> hardware_cap;       // hardware limit reported by the backend / policy

  bool is_thermally_constrained() const noexcept { return thermal.state() == ThermalState::THERMALLY_CONSTRAINED; }
};

class Governor {
 public:
  Governor(Clock& clock, ControlBackend& backend, GovernorConfig cfg = {})
      : clock_(clock), backend_(backend), cfg_(cfg),
        authority_(cfg.epoch, cfg.boot), engine_(DecisionGeneration::first()),
        history_(4096) {
    policy_ = PowerPolicy::defaults(PolicyId::allocate(), "default");
    policy_.generation = PolicyGeneration();  // no policy installed yet; first install advances to 1
  }

  // ---- Domain tree -------------------------------------------------------
  PowerDomainId add_domain(PowerDomainId id, PowerDomainType type,
                           std::optional<PowerDomainId> parent, std::string name, bool physical = false) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    return domains_.add(id, type, parent, std::move(name), physical);
  }
  bool has_domain(PowerDomainId id) const { std::shared_lock<std::shared_mutex> lk(mu_); return domains_.contains(id); }
  PowerDomainTree domains() const { std::shared_lock<std::shared_mutex> lk(mu_); return domains_; }

  // ---- Policy ------------------------------------------------------------
  // Install a policy; a stale or equal generation is rejected (no rollback).
  bool install_policy(const PowerPolicy& p) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (!p.id.is_valid()) return false;
    if (p.generation <= policy_.generation) return false;
    // Ensure the policy carries valid class rules.
    if (p.class_rules.empty()) return false;
    try { p.validate(); } catch (const std::invalid_argument&) { return false; }
    policy_ = p;
    apply_policy_locked();
    authority_.set_policy(policy_.generation);
    history_.append(ChangeKind::POLICY_CHANGED, "policy gen " + policy_.generation.to_string(), clock_.now());
    return true;
  }
  PowerPolicy current_policy() const { std::shared_lock<std::shared_mutex> lk(mu_); return policy_; }

  // ---- Authority ---------------------------------------------------------
  CoordinatorEpoch epoch() const { std::shared_lock<std::shared_mutex> lk(mu_); return authority_.epoch(); }
  // Reservations made under the earlier epoch can be released but not taken any further.
  void roll_epoch() {
    std::unique_lock<std::shared_mutex> lk(mu_);
    authority_.roll_epoch();
    cfg_.epoch = authority_.epoch();
    history_.append(ChangeKind::AUTHORITY_ROLLED, "epoch " + authority_.epoch().to_string(), clock_.now());
  }

  // ---- Budgets -----------------------------------------------------------
  bool install_budget(const PowerBudget& b) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    const bool ok = budgets_.install(b);
    if (ok) history_.append(ChangeKind::BUDGET_CHANGED, "budget " + b.id.to_string(), clock_.now());
    return ok;
  }
  bool has_budget(BudgetId id) const { std::shared_lock<std::shared_mutex> lk(mu_); return budgets_.has(id); }
  Watts budget_available(BudgetId id) const { std::shared_lock<std::shared_mutex> lk(mu_); return budgets_.available(id); }

  // ---- Reservations (through ReservationManager) -------------------------
  ReservationManager::Result plan_reservation(WorkloadId wl, WorkloadPowerClass cls, PowerDomainId scope,
                                              BudgetId budget, Watts power, Joules energy,
                                              PolicyGeneration pol, DeviceGeneration dev,
                                              Timestamp now, Duration validity) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (!budgets_.has(budget)) return refused("unknown budget");
    if (!power.is_positive()) return refused("requested power must be positive");
    if (stale_policy_locked(pol)) return refused("stale policy generation");
    AuthorityEnvelope env = make_envelope();
    auto r = reservations_.plan(wl, cls, scope, budget, power, energy, pol, dev, env, now, validity);
    if (r.ok) {
      res_index_.add(r.id, budget, wl, ReservationState::PLANNED);
      history_.append(ChangeKind::RESERVATION_PLANNED, "reservation " + r.id.to_string() + " planned", now);
    }
    return r;
  }

  ReservationManager::Result validate_reservation(ReservationId id, PolicyGeneration pol, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (auto why = stale_authority_locked(id)) return refused(*why);
    return settle_locked(id, reservations_.validate(id, pol), now);
  }
  ReservationManager::Result reserve_reservation(ReservationId id, BudgetGeneration bg, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (auto why = stale_authority_locked(id)) return refused(*why);
    auto r = reservations_.reserve(id, budgets_, bg, now);
    if (!r.ok && reclaim_expired_locked(now)) r = reservations_.reserve(id, budgets_, bg, now);
    return settle_locked(id, std::move(r), now);
  }
  ReservationManager::Result admit_reservation(ReservationId id, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (auto why = stale_authority_locked(id)) return refused(*why);
    return settle_locked(id, reservations_.admit(id, now), now);
  }
  ReservationManager::Result activate_reservation(ReservationId id, BudgetGeneration bg, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (auto why = stale_authority_locked(id)) return refused(*why);
    return settle_locked(id, reservations_.activate(id, budgets_, bg, now), now);
  }
  ReservationManager::Result release_reservation(ReservationId id, BudgetGeneration bg, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    return settle_locked(id, reservations_.release(id, budgets_, bg, now), now);
  }
  // Releases a reservation whose owner is gone, whatever happened to its budget since.
  ReservationManager::Result revoke_reservation(ReservationId id, Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (!reservations_.exists(id)) return refused("unknown reservation");
    const BudgetId b = reservations_.get(id).budget;
    const BudgetGeneration bg = budgets_.has(b) ? budgets_.get(b).generation : BudgetGeneration();
    return settle_locked(id, reservations_.release(id, budgets_, bg, now), now);
  }
  // Ends reservations that were never activated in time; returns how many.
  std::size_t expire_reservations(Timestamp now) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    return reclaim_expired_locked(now);
  }
  ReservationState reservation_state(ReservationId id) const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return reservations_.state(id);
  }
  Reservation reservation(ReservationId id) const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return reservations_.get(id);
  }
  BudgetManager& budget_manager() { return budgets_; }

  // ---- Observations ------------------------------------------------------
  // Without an accelerator the sample is of the governor's own device.
  ObservationId observe_backend(const BackendSample& sample, Timestamp now, AcceleratorId accel = AcceleratorId()) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    return ingest_locked(sample, now, accel);
  }

  // Sample the backend outside the lock, then ingest inside.
  ObservationId poll(Timestamp now) {
    Timestamp t = now.is_zero() ? clock_.now() : now;
    BackendSample sample = backend_.sample();        // no lock held
    std::unique_lock<std::shared_mutex> lk(mu_);
    return ingest_locked(sample, t, AcceleratorId());
  }

  // ---- Decisions ---------------------------------------------------------
  // Fill decision input from device state + budget and evaluate.
  Decision decide_for(BudgetId budget, WorkloadId wl, WorkloadPowerClass cls, Watts requested,
                      Joules requested_energy, double requested_duration_s, Timestamp now,
                      AcceleratorId accel = AcceleratorId()) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    return decide_locked(budget, wl, cls, requested, requested_energy, requested_duration_s, now, accel);
  }

  // ---- Energy / accounting -----------------------------------------------
  void account_energy(WorkloadId wl, Joules energy, EnergyProvenance prov, Timestamp now,
                      AcceleratorId accel = AcceleratorId()) {
    std::unique_lock<std::shared_mutex> lk(mu_);
    workload_meter_[wl].add(energy, prov, now);
    if (DeviceState* ds = device_ptr_locked(accel)) ds->meter.add(energy, prov, now);
    total_meter_.add(energy, prov, now);
    energy_window_.record(energy, now);
  }
  Joules energy_by(EnergyProvenance p) const { std::shared_lock<std::shared_mutex> lk(mu_); return total_meter_.by(p); }
  Joules total_energy() const { std::shared_lock<std::shared_mutex> lk(mu_); return total_meter_.total(); }

  // ---- Hardware control (outside the lock) -------------------------------
  ControlResult set_power_limit(std::optional<Watts> limit) {
    if (limit) {
      std::shared_lock<std::shared_mutex> lk(mu_);
      if (!policy_.hardware_controls.set_power_limit) return ControlResult::PERMISSION_DENIED;
      if (policy_.device_hard_cap && *limit > *policy_.device_hard_cap) return ControlResult::NOT_APPLIED;
    }
    ControlResult r = backend_.set_power_limit(limit);   // no lock held
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (r == ControlResult::APPLIED) {
      history_.append(ChangeKind::POWER_CONTROL_CAPABILITY_CHANGED,
                      limit ? "power limit set to " + limit->to_string() : "power limit cleared", clock_.now());
    }
    return r;
  }
  ControlResult restore_power_limit() {
    ControlResult r = backend_.restore_power_limit();
    return r;
  }
  std::optional<Watts> applied_limit() const { return backend_.applied_limit(); }

  // ---- Queries -----------------------------------------------------------
  std::size_t active_reservations() const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return reservations_.active_count();
  }
  std::vector<ReservationId> reservations_by_budget(BudgetId b) const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return res_index_.by_budget(b);
  }
  bool accounting_consistent() const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    return budgets_.accounting_consistent() && reservations_.audit_no_leaks(clock_.now());
  }
  ChangeHistory history() const { std::shared_lock<std::shared_mutex> lk(mu_); return history_; }
  GovernorConfig config() const { std::shared_lock<std::shared_mutex> lk(mu_); return cfg_; }

  // ---- Persistence -------------------------------------------------------
  // False, with nothing written, when the state could not be loaded again.
  bool save(const std::string& path) {
    std::lock_guard<std::mutex> order(save_mu_);   // an older state never replaces a newer one
    std::string err;
    try {
      PersistEnvelope env;
      {
        std::shared_lock<std::shared_mutex> lk(mu_);
        if (!validate_budget_hierarchy(budgets_)) return false;
        env.blob = encode_state();
      }
      if (!persist_write(path, encode_envelope(env), err)) return false;
    } catch (const std::exception&) {
      return false;
    }
    lock_holder lk(mu_);
    history_.append(ChangeKind::RECOVERED, "state saved to " + path, clock_.now());
    return true;
  }

  bool load(const std::string& path) {
    std::vector<std::uint8_t> bytes;
    std::string err;
    if (!persist_read(path, bytes, err)) return false;
    EnvelopeResult er = decode_envelope(bytes.data(), bytes.size());
    if (!er.ok) return false;
    std::unique_lock<std::shared_mutex> lk(mu_);
    if (!decode_state(er.envelope.blob, er.envelope.schema)) return false;
    history_.append(ChangeKind::RECOVERED, "state recovered from " + path, clock_.now());
    return true;
  }

  // Clear the decision hysteresis (used to prove eligibility returns once a constraint is removed).
  void reset_hysteresis() {
    std::unique_lock<std::shared_mutex> lk(mu_);
    engine_.reset_hysteresis();
  }

  // Stable digest of the persisted state (deterministic), values independent of wall clock.
  std::string state_digest() const {
    std::shared_lock<std::shared_mutex> lk(mu_);
    const std::vector<std::uint8_t> b = encode_state();
    return digest_hex(std::string(reinterpret_cast<const char*>(b.data()), b.size()));
  }

  // Recovered telemetry must never be treated as CURRENT: on load we clear live device state.
  void invalidate_live_telemetry() {
    std::unique_lock<std::shared_mutex> lk(mu_);
    invalidate_live_telemetry_locked();
  }

 private:
  using lock_holder = std::unique_lock<std::shared_mutex>;

  static ReservationManager::Result refused(std::string why) {
    return ReservationManager::Result{false, std::move(why), ReservationId()};
  }
  bool stale_policy_locked(PolicyGeneration g) const noexcept {
    return !policy_.generation.is_null() && g != policy_.generation;   // null: nothing installed yet
  }
  // Why a reservation may not be taken further: what it was planned under is no longer in force.
  std::optional<std::string> stale_authority_locked(ReservationId id) const {
    if (!reservations_.exists(id)) return "unknown reservation";
    const Reservation& r = reservations_.get(id);
    if (r.authority.epoch != authority_.epoch()) return "stale coordinator epoch";
    if (r.authority.boot != authority_.boot()) return "stale worker boot";
    if (stale_policy_locked(r.policy_generation)) return "stale policy generation";
    return std::nullopt;
  }
  // Brings index and history up to what an operation did, whether or not it succeeded.
  ReservationManager::Result settle_locked(ReservationId id, ReservationManager::Result r, Timestamp now) {
    if (reservations_.exists(id)) track_locked(id, now);
    for (const ReservationId gone : reservations_.forget_settled()) res_index_.remove(gone);
    return r;
  }
  void track_locked(ReservationId id, Timestamp now) {
    const Reservation& r = reservations_.get(id);
    if (res_index_.state_of(id) == r.state) return;
    res_index_.set_state(id, r.budget, r.workload, r.state);
    ChangeKind kind;
    switch (r.state) {
      case ReservationState::RESERVED: kind = ChangeKind::RESERVATION_RESERVED; break;
      case ReservationState::ACTIVE: kind = ChangeKind::RESERVATION_ACTIVATED; break;
      case ReservationState::RELEASED: kind = ChangeKind::RESERVATION_RELEASED; break;
      case ReservationState::EXPIRED: kind = ChangeKind::RESERVATION_EXPIRED; break;
      default: return;
    }
    history_.append(kind, "reservation " + id.to_string() + " " + std::string(to_string(r.state)), now);
  }
  std::size_t reclaim_expired_locked(Timestamp now) {
    const std::vector<ReservationId> ended = reservations_.reclaim_expired(budgets_, now);
    for (const ReservationId id : ended) track_locked(id, now);
    for (const ReservationId gone : reservations_.forget_settled()) res_index_.remove(gone);
    return ended.size();
  }

  // What the policy says about devices reaches the devices.
  void apply_policy_locked(DeviceState& ds) const {
    ds.thermal.set_thresholds(policy_.thermal_thresholds);
    if (!(ds.burst.limits() == policy_.burst_limits)) ds.burst.set_limits(policy_.burst_limits);
  }
  void apply_policy_locked() {
    for (auto& [id, ds] : devices_) { (void)id; apply_policy_locked(ds); }
    if (!(energy_window_.config() == policy_.energy_window)) energy_window_.set_config(policy_.energy_window);
  }

  AuthorityEnvelope make_envelope() const noexcept {
    AuthorityEnvelope e;
    e.epoch = authority_.epoch();
    e.boot = authority_.boot();
    e.policy = authority_.policy();
    e.budget = authority_.budget();
    e.reservation = authority_.reservation();
    e.observation = authority_.observation();
    e.decision = authority_.decision();
    e.device = authority_.device();
    return e;
  }

  // --- ingestion (must hold lock) ----------------------------------------
  ObservationId ingest_locked(const BackendSample& sample, Timestamp now, AcceleratorId source) {
    if (!sample.any_present()) {
      history_.append(ChangeKind::OBSERVATION_REJECTED, "empty sample", now);
      return ObservationId::invalid();
    }
    const AcceleratorId accel = source.is_valid() ? source : default_accel_;
    auto [slot, created] = devices_.try_emplace(accel);
    DeviceState& ds = slot->second;
    if (created) {
      ds.accel = accel;
      apply_policy_locked(ds);
    }
    if (sample.temperature && now < ds.thermal.last_observation()) {
      throw std::invalid_argument("pg: out-of-order temperature sample");
    }
    if (sample.power) {
      // record() validates the sample (finite, non-negative, in order) and throws before any
      // device state changes, so a rejected sample leaves the device as it was.
      ds.power_window.record(now, *sample.power);
      ds.latest = sample;
      ds.last_observed = now;
      ds.hardware_cap = sample.power_limit;
    }
    ds.caps = backend_.capabilities();
    ds.obs_gen = ds.obs_gen.next();
    const ObservationId id = ObservationId::allocate();
    if (sample.temperature) {
      const ThermalState before = ds.thermal.state();
      const ThermalState after = ds.thermal.observe(*sample.temperature, now);
      if (after != before && after == ThermalState::THERMALLY_CONSTRAINED) {
        history_.append(ChangeKind::DEVICE_THERMALLY_CONSTRAINED, "device thermally constrained", now);
      } else if (after != before && after == ThermalState::RECOVERING) {
        history_.append(ChangeKind::DEVICE_RECOVERED, "device recovering", now);
      }
    }
    // energy_total is a cumulative hardware counter and is intentionally not folded into the
    // provenance-aware meter here (that would double count). It is retained in the sample for
    // window/history use by callers.
    authority_.advance_observation(ds.obs_gen);
    history_.append(ChangeKind::OBSERVATION_ACCEPTED, "power observation " + id.to_string(), now);
    return id;
  }

  // --- decision (must hold lock) -----------------------------------------
  Decision decide_locked(BudgetId budget, WorkloadId wl, WorkloadPowerClass cls, Watts requested,
                         Joules requested_energy, double requested_duration_s, Timestamp now, AcceleratorId accel) {
    if (!std::isfinite(requested_duration_s)) throw std::invalid_argument("pg: requested duration must be finite");
    if (budgets_.has(budget) && requested > budgets_.available(budget)) reclaim_expired_locked(now);
    DecisionInput in;
    in.workload = wl;
    in.power_class = cls;
    in.rule = policy_.rule_for(cls);
    in.policy = policy_;
    in.policy_current = true;
    in.requested_power = requested;
    in.requested_energy = requested_energy;
    in.requested_duration_s = requested_duration_s;
    in.requested_perf = requested_perf_for(cls);

    DeviceState* ds = device_ptr_locked(accel);
    // Compute the authoritative hardware ceiling: the min of fleet/node/device caps and any
    // backend-reported hardware limit.
    std::optional<Watts> cap;
    auto tighten = [&cap](const std::optional<Watts>& v) {
      if (v && v->is_non_negative()) cap = cap ? Watts(std::min(cap->value(), v->value())) : v;
    };
    tighten(policy_.fleet_hard_cap);
    tighten(policy_.node_hard_cap);
    tighten(policy_.device_hard_cap);
    if (ds) tighten(ds->hardware_cap);
    in.hardware_cap = cap;

    if (ds) {
      in.power_known = ds->latest && ds->latest->power.has_value();
      if (in.power_known) in.current_power = *ds->latest->power;
      in.average_known = ds->power_window.size() >= 2;
      in.average_power = Watts(ds->power_window.average_power());
      in.thermal_known = ds->thermal.state() != ThermalState::UNKNOWN;
      in.thermal_state = ds->thermal.state();
      if (in.hardware_cap && in.hardware_cap->is_positive()) {
        const std::optional<Celsius> temp = ds->thermal.last_temperature();
        if (temp) in.thermal_ceiling = ds->thermal.permitted_power(*in.hardware_cap, temp);
      }
      in.hardware_throttled = ds->latest && ds->latest->throttled;
      in.burst_utilization = ds->burst.utilization(now);
      in.power_freshness = freshness_of_locked(ds->last_observed, now);
      // A device that has reported its temperature is not judged without a recent one.
      if (ds->thermal.last_temperature())
        in.power_freshness = std::max(in.power_freshness, freshness_of_locked(ds->thermal.last_observation(), now));
      in.evidence = ds->latest ? ds->latest->provenance : EnergyProvenance::UNKNOWN;
    } else {
      in.power_freshness = FreshnessState::EXPIRED;
      in.evidence = EnergyProvenance::UNKNOWN;
    }

    if (budget.is_valid() && budgets_.has(budget)) {
      in.budget_available = budgets_.available(budget);
      in.budget_applied = budget;
      in.parent_budgets = budgets_.chain(budget);
    } else if (budget.is_valid()) {
      in.budget_unknown = budget;
    }
    in.soft_target = policy_.soft_target;
    if (in.budget_applied) {
      const Watts soft = budgets_.get(budget).soft_target;   // 0: none
      if (soft.is_positive() && (!in.soft_target || soft < *in.soft_target)) in.soft_target = soft;
    }
    // A burst is what goes beyond the soft target; without a duration it may last the whole window.
    Joules burst(0.0);
    if (ds && in.soft_target && requested > *in.soft_target) {
      const double s = requested_duration_s > 0.0 ? requested_duration_s : policy_.burst_limits.window.seconds_f();
      burst = Joules((requested.value() - in.soft_target->value()) * s);
      in.burst_available = ds->burst.can_burst(burst, now);
    }
    in.energy_window_used = energy_window_.consumed(now);
    in.energy_known = policy_.energy_window.enforce;
    in.active_reservations = reservations_.active_count();

    const std::optional<DecisionVerdict> before = engine_.last_verdict();
    Decision d = engine_.evaluate(in, now);
    authority_.advance_decision(d.generation);
    if (d.verdict == DecisionVerdict::ALLOW && burst.is_positive() && ds->burst.consume(burst, now) &&
        ds->burst.exhausted(now)) {
      history_.append(ChangeKind::BURST_EXHAUSTED, "burst budget used up", now);
    }
    if (d.verdict != before.value_or(DecisionVerdict::ALLOW)) {
      history_.append(ChangeKind::DECISION_CHANGED,
                      "decision " + std::string(to_string(d.verdict)) + " " + d.digest, now);
    }
    return d;
  }

  static PerformanceState requested_perf_for(WorkloadPowerClass cls) {
    switch (cls) {
      case WorkloadPowerClass::LATENCY_CRITICAL: return PerformanceState::MAX_PERFORMANCE;
      case WorkloadPowerClass::ENERGY_OPTIMIZED: return PerformanceState::ECO;
      default: return PerformanceState::BALANCED;
    }
  }

  FreshnessState freshness_of_locked(Timestamp observed, Timestamp now) const noexcept {
    if (observed.is_zero()) return FreshnessState::EXPIRED;
    FreshnessClassifier fc({policy_.observation_freshness, policy_.observation_stale, policy_.observation_expired});
    return fc.classify(now, observed);
  }

  DeviceState* device_ptr_locked(AcceleratorId accel) noexcept {
    auto it = devices_.find(accel.is_valid() ? accel : default_accel_);
    return it == devices_.end() ? nullptr : &it->second;
  }

  // --- persistence encode / decode ---------------------------------------
  std::vector<std::uint8_t> encode_state() const {
    BinWriter w;
    w.u64(authority_.epoch().raw());
    w.u64(authority_.boot().raw());
    w.u64(cfg_.node.raw());
    w.u64(policy_.generation.raw());
    w.str(policy_.name);
    // policy scalar knobs
    w.bool_(policy_.fleet_hard_cap.has_value());
    if (policy_.fleet_hard_cap) w.f64(policy_.fleet_hard_cap->value());
    w.bool_(policy_.node_hard_cap.has_value());
    if (policy_.node_hard_cap) w.f64(policy_.node_hard_cap->value());
    w.bool_(policy_.device_hard_cap.has_value());
    if (policy_.device_hard_cap) w.f64(policy_.device_hard_cap->value());
    w.bool_(policy_.soft_target.has_value());
    if (policy_.soft_target) w.f64(policy_.soft_target->value());

    // budgets
    const auto budgets = budgets_.snapshots();
    w.u32(static_cast<std::uint32_t>(budgets.size()));
    for (const auto& b : budgets) {
      w.u64(b.id.raw());
      w.u64(b.generation.raw());
      w.u64(b.domain.raw());
      w.u64(b.parent && b.parent->is_valid() ? b.parent->raw() : 0);
      w.str(b.name);
      w.f64(b.hard_max.value());
      w.f64(b.soft_target.value());
      w.f64(b.min_reserve.value());
      w.f64(b.burst_allowance.value());
      w.i64(b.burst_window.ns());
      w.i64(b.recovery.ns());
      w.i32(b.priority);
      w.bool_(b.authoritative);
    }

    // reservations
    const auto reses = reservations_.all();
    w.u32(static_cast<std::uint32_t>(reses.size()));
    for (const auto& r : reses) {
      w.u64(r.id.raw());
      w.u64(r.budget.raw());
      w.u64(r.workload.raw());
      w.u8(static_cast<std::uint8_t>(r.power_class));
      w.f64(r.requested_power.value());
      w.f64(r.requested_energy.value());
      w.u64(r.policy_generation.raw());
      w.u64(r.device_generation.raw());
      w.u64(r.budget_generation.raw());
      w.u64(r.authority.epoch.raw());
      w.u64(r.authority.boot.raw());
      w.i64(r.created.ns());
      w.i64(r.validity.ns());
      w.u8(static_cast<std::uint8_t>(r.state));
      w.f64(r.reserved_power.value());
      w.f64(r.energy_used.value());
    }

    // Ordered, so that equal states have equal records.
    std::vector<std::pair<WorkloadId, const EnergyMeter*>> meters;
    for (const auto& [wl, meter] : workload_meter_) meters.emplace_back(wl, &meter);
    std::sort(meters.begin(), meters.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    w.u32(static_cast<std::uint32_t>(meters.size()));
    for (const auto& [wl, meter] : meters) {
      w.u64(wl.raw());
      double sum = 0.0;
      for (std::size_t p = 0; p < 5; ++p) sum += meter->by(static_cast<EnergyProvenance>(p)).value();
      w.f64(sum);
    }

    // --- schema 2: what the record above leaves out ---
    encode_policy(w, policy_);
    for (const auto& b : budgets) w.u64(b.policy_generation.raw());
    for (const auto& r : reses) {
      w.u64(r.generation.raw()); w.u64(r.request_class.raw()); w.u64(r.scope.raw());
      w.i64(r.activated_at.ns()); w.i64(r.released_at.ns());
    }
    for (const auto& [wl, meter] : meters) { (void)wl; encode_meter(w, *meter); }
    encode_meter(w, total_meter_);
    std::vector<std::pair<std::size_t, const PowerDomain*>> domains;   // parents before children
    for (const auto& [id, d] : domains_.all()) domains.emplace_back(domains_.ancestors(id).size(), &d);
    std::sort(domains.begin(), domains.end(), [](const auto& a, const auto& b) {
      return a.first != b.first ? a.first < b.first : a.second->id < b.second->id;
    });
    w.u32(static_cast<std::uint32_t>(domains.size()));
    for (const auto& [depth, d] : domains) {
      (void)depth;
      w.u64(d->id.raw()); w.u8(static_cast<std::uint8_t>(d->type)); w.u64(d->parent ? d->parent->raw() : 0);
      w.str(d->name); w.bool_(d->physical);
    }
    return w.take();
  }

  static void encode_meter(BinWriter& w, const EnergyMeter& m) {
    for (std::size_t p = 0; p < 5; ++p) w.real(m.by(static_cast<EnergyProvenance>(p)).value());
  }
  static bool decode_meter(BinReader& r, EnergyMeter& m, Timestamp now) {
    for (std::size_t p = 0; p < 5; ++p) {
      double v; if (!r.real(v)) return false;
      if (v != 0.0) m.add(Joules(v), static_cast<EnergyProvenance>(p), now);
    }
    return true;
  }

  static void encode_policy(BinWriter& w, const PowerPolicy& p) {
    w.u64(p.id.raw());
    const ThermalThresholds& t = p.thermal_thresholds;
    for (const Celsius c : {t.cool_max, t.normal_max, t.warm_max, t.hot_max, t.recovery_margin}) w.real(c.value());
    w.real(t.constrained_reduction); w.i32(t.constrained_confirm_count);
    w.real(p.energy_window.budget.value()); w.i64(p.energy_window.window.ns()); w.bool_(p.energy_window.enforce);
    w.real(p.burst_limits.allowance.value()); w.i64(p.burst_limits.window.ns()); w.i64(p.burst_limits.refill.ns());
    w.bool_(p.burst_limits.enabled);
    w.i32(p.default_priority); w.real(p.min_reserve_fraction);
    w.bool_(p.oversubscription.allowed); w.real(p.oversubscription.max_overcommit_factor);
    w.bool_(p.oversubscription.require_authority);
    w.u8(static_cast<std::uint8_t>(p.degraded_mode));
    w.bool_(p.hardware_controls.set_power_limit); w.bool_(p.hardware_controls.set_clocks);
    for (const Duration d : {p.observation_freshness, p.observation_stale, p.observation_expired, p.min_stable_duration,
                             p.decision_hysteresis, p.recovery_threshold}) w.i64(d.ns());
    std::vector<WorkloadPowerClass> classes;
    for (const auto& [c, rule] : p.class_rules) { (void)rule; classes.push_back(c); }
    std::sort(classes.begin(), classes.end());
    w.u32(static_cast<std::uint32_t>(classes.size()));
    for (const WorkloadPowerClass c : classes) {
      const WorkloadClassRule& rule = p.class_rules.at(c);
      w.u8(static_cast<std::uint8_t>(c)); w.i32(rule.priority);
      w.bool_(rule.max_power_share.has_value()); w.real(rule.max_power_share ? rule.max_power_share->value() : 0.0);
      w.bool_(rule.energy_target.has_value()); w.real(rule.energy_target ? rule.energy_target->value() : 0.0);
      w.bool_(rule.burst_eligible); w.i32(rule.latency_sensitivity); w.i32(rule.throttling_tolerance);
      w.real(rule.min_service_level);
    }
  }
  static bool decode_policy(BinReader& r, PowerPolicy& p) {
    std::uint64_t id; if (!r.u64(id) || id == 0) return false;
    p.id = PolicyId::from_raw(id);
    ThermalThresholds& t = p.thermal_thresholds;
    double v; std::int64_t ns; std::int64_t refill; std::uint8_t e; bool flag;
    for (Celsius* c : {&t.cool_max, &t.normal_max, &t.warm_max, &t.hot_max, &t.recovery_margin}) {
      if (!r.real(v)) return false;
      *c = Celsius(v);
    }
    if (!r.real(t.constrained_reduction) || !r.i32(t.constrained_confirm_count)) return false;
    if (!r.real(v) || !r.i64(ns) || !r.bool_(p.energy_window.enforce)) return false;
    p.energy_window.budget = Joules(v); p.energy_window.window = Duration::nanoseconds(ns);
    if (!r.real(v) || !r.i64(ns) || !r.i64(refill) || !r.bool_(p.burst_limits.enabled)) return false;
    p.burst_limits.allowance = Watts(v); p.burst_limits.window = Duration::nanoseconds(ns);
    p.burst_limits.refill = Duration::nanoseconds(refill);
    std::int32_t prio; if (!r.i32(prio) || !r.real(p.min_reserve_fraction)) return false;
    p.default_priority = prio;
    if (!r.bool_(p.oversubscription.allowed) || !r.real(p.oversubscription.max_overcommit_factor) ||
        !r.bool_(p.oversubscription.require_authority)) return false;
    if (!r.u8(e) || e > static_cast<std::uint8_t>(DegradedMode::UNCHANGED)) return false;
    p.degraded_mode = static_cast<DegradedMode>(e);
    if (!r.bool_(p.hardware_controls.set_power_limit) || !r.bool_(p.hardware_controls.set_clocks)) return false;
    for (Duration* d : {&p.observation_freshness, &p.observation_stale, &p.observation_expired, &p.min_stable_duration,
                        &p.decision_hysteresis, &p.recovery_threshold}) {
      if (!r.i64(ns)) return false;
      *d = Duration::nanoseconds(ns);
    }
    std::uint32_t n; if (!r.u32(n) || n > 8) return false;
    p.class_rules.clear();
    for (std::uint32_t i = 0; i < n; ++i) {
      WorkloadClassRule rule; std::int32_t a, b, c;
      if (!r.u8(e) || e > static_cast<std::uint8_t>(WorkloadPowerClass::CUSTOM) || !r.i32(a)) return false;
      rule.cls = static_cast<WorkloadPowerClass>(e); rule.priority = a;
      if (!r.bool_(flag) || !r.real(v)) return false;
      if (flag) rule.max_power_share = Watts(v);
      if (!r.bool_(flag) || !r.real(v)) return false;
      if (flag) rule.energy_target = Joules(v);
      if (!r.bool_(rule.burst_eligible) || !r.i32(b) || !r.i32(c) || !r.real(rule.min_service_level)) return false;
      rule.latency_sensitivity = b; rule.throttling_tolerance = c;
      if (!p.class_rules.emplace(rule.cls, rule).second) return false;
    }
    p.validate();
    return true;
  }

  // Decode into fresh state; the live state is replaced only once the whole record has been
  // accepted, so a rejected load leaves the governor exactly as it was.
  bool decode_state(const std::vector<std::uint8_t>& blob, std::uint32_t schema) {
    try {
      return decode_state_and_commit(blob, schema);
    } catch (const std::exception&) {
      return false;  // a value the typed model rejects inside an otherwise well-formed record
    }
  }

  bool decode_state_and_commit(const std::vector<std::uint8_t>& blob, std::uint32_t schema) {
    BinReader r(blob);
    std::uint64_t epoch, boot, node, polgen;
    std::string polname;
    if (!r.u64(epoch) || !r.u64(boot) || !r.u64(node) || !r.u64(polgen)) return false;
    if (!r.str(polname)) return false;
    PowerPolicy p = PowerPolicy::defaults();
    p.id = PolicyId::allocate();
    p.name = polname;
    p.generation = PolicyGeneration::from_raw(polgen);
    // policy scalar knobs
    bool b1; if (!r.bool_(b1)) return false;
    if (b1) { double v; if (!r.f64(v)) return false; p.fleet_hard_cap = Watts(v); }
    bool b2; if (!r.bool_(b2)) return false;
    if (b2) { double v; if (!r.f64(v)) return false; p.node_hard_cap = Watts(v); }
    bool b3; if (!r.bool_(b3)) return false;
    if (b3) { double v; if (!r.f64(v)) return false; p.device_hard_cap = Watts(v); }
    bool b4; if (!r.bool_(b4)) return false;
    if (b4) { double v; if (!r.f64(v)) return false; p.soft_target = Watts(v); }

    BudgetManager budgets;
    std::vector<std::uint64_t> policy_gens;   // in budget order
    std::uint32_t nbudgets; if (!r.u32(nbudgets)) return false;
    if (nbudgets > 100000) return false;
    for (std::uint32_t i = 0; i < nbudgets; ++i) {
      std::uint64_t bid, bgen, dom, parent; std::string name;
      double hmax, soft, reserve, burst; std::int64_t bw, rec; std::int32_t pri; bool auth;
      if (!r.u64(bid) || !r.u64(bgen) || !r.u64(dom) || !r.u64(parent)) return false;
      if (!r.str(name)) return false;
      if (!r.f64(hmax) || !r.f64(soft) || !r.f64(reserve) || !r.f64(burst)) return false;
      if (!r.i64(bw) || !r.i64(rec)) return false;
      if (!r.i32(pri) || !r.bool_(auth)) return false;
      if (hmax < 0.0 || soft < 0.0 || reserve < 0.0 || burst < 0.0) return false;
      PowerBudget b;
      b.id = BudgetId::from_raw(bid); b.generation = BudgetGeneration::from_raw(bgen);
      b.domain = PowerDomainId::from_raw(dom); b.parent = BudgetId::from_raw(parent);
      b.name = name; b.hard_max = Watts(hmax); b.soft_target = Watts(soft);
      b.min_reserve = Watts(reserve); b.burst_allowance = Watts(burst);
      b.burst_window = Duration::nanoseconds(bw); b.recovery = Duration::nanoseconds(rec);
      b.priority = pri; b.authoritative = auth;
      if (!budgets.install(b)) return false;   // duplicate ID / generation rollback / cycle -> reject
    }
    // validate budget hierarchy: every parent must exist; no cycles.
    if (!validate_budget_hierarchy(budgets)) return false;

    std::vector<Reservation> restored;
    std::uint32_t nres; if (!r.u32(nres)) return false;
    if (nres > 100000) return false;
    for (std::uint32_t i = 0; i < nres; ++i) {
      std::uint64_t rid, bid, wl, rpol, rdev, rbg, repoch, rboot;
      double power, energy, reserved, energy_used;
      std::uint8_t cls, state;
      std::int64_t created, validity;
      if (!r.u64(rid) || !r.u64(bid) || !r.u64(wl) || !r.u8(cls)) return false;
      if (!r.f64(power) || !r.f64(energy)) return false;
      if (!r.u64(rpol) || !r.u64(rdev) || !r.u64(rbg)) return false;
      if (!r.u64(repoch) || !r.u64(rboot)) return false;
      if (!r.i64(created) || !r.i64(validity)) return false;
      if (!r.u8(state)) return false;
      if (!r.f64(reserved) || !r.f64(energy_used)) return false;
      if (cls > 7 || state > 6) return false;              // invalid enums
      if (!std::isfinite(power) || !std::isfinite(energy) || power < 0.0 ||
          !std::isfinite(reserved) || reserved < 0.0 || !std::isfinite(energy_used) || energy_used < 0.0) {
        return false;                                      // NaN/Inf / negative rejection
      }
      Reservation rr;
      rr.id = ReservationId::from_raw(rid);
      rr.budget = BudgetId::from_raw(bid);
      rr.workload = WorkloadId::from_raw(wl);
      rr.power_class = static_cast<WorkloadPowerClass>(cls);
      rr.requested_power = Watts(power);
      rr.requested_energy = Joules(energy);
      rr.policy_generation = PolicyGeneration::from_raw(rpol);
      rr.device_generation = DeviceGeneration::from_raw(rdev);
      rr.budget_generation = BudgetGeneration::from_raw(rbg);
      rr.authority.epoch = CoordinatorEpoch::from_raw(repoch);
      rr.authority.boot = WorkerBootId::from_raw(rboot);
      rr.created = Timestamp::from_ns(created);
      rr.validity = Duration::nanoseconds(validity);
      rr.state = static_cast<ReservationState>(state);
      rr.reserved_power = Watts(reserved);
      rr.energy_used = Joules(energy_used);
      if (!rr.id.is_valid()) return false;
      restored.push_back(rr);
      // Re-book exactly the capacity the reservation held at save time: its usage once active,
      // its reservation while reserved/admitted or expired before release. A holding reservation
      // whose budget chain does not exist is an impossible state.
      const bool holds = rr.reserved_power.is_positive() &&
          (rr.state == ReservationState::RESERVED || rr.state == ReservationState::ADMITTED ||
           rr.state == ReservationState::ACTIVE || rr.state == ReservationState::EXPIRED);
      if (holds && !budgets.restore_booking(rr.budget, rr.reserved_power, rr.state == ReservationState::ACTIVE)) {
        return false;
      }
    }

    std::unordered_map<WorkloadId, EnergyMeter> meters;
    std::vector<WorkloadId> metered;
    std::uint32_t nwl; if (!r.u32(nwl)) return false;
    if (nwl > 100000) return false;
    for (std::uint32_t i = 0; i < nwl; ++i) {
      std::uint64_t wl; double en; if (!r.u64(wl) || !r.f64(en)) return false;
      if (en < 0.0 || !std::isfinite(en)) return false;
      EnergyMeter m;
      // The first schema did not say where the energy came from.
      if (schema < 2 && en > 0.0) m.add(Joules(en), EnergyProvenance::UNKNOWN, clock_.now());
      if (!meters.emplace(WorkloadId::from_raw(wl), m).second) return false;
      metered.push_back(WorkloadId::from_raw(wl));
    }

    EnergyMeter total;
    PowerDomainTree domains;
    if (schema >= 2) {
      if (!decode_policy(r, p)) return false;
      for (std::uint32_t i = 0; i < nbudgets; ++i) { std::uint64_t g; if (!r.u64(g)) return false; policy_gens.push_back(g); }
      for (Reservation& rr : restored) {
        std::uint64_t gen, rc, scope; std::int64_t act, rel;
        if (!r.u64(gen) || !r.u64(rc) || !r.u64(scope) || !r.i64(act) || !r.i64(rel)) return false;
        rr.generation = ReservationGeneration::from_raw(gen); rr.request_class = RequestClassId::from_raw(rc);
        rr.scope = PowerDomainId::from_raw(scope);
        rr.activated_at = Timestamp::from_ns(act); rr.released_at = Timestamp::from_ns(rel);
      }
      for (const WorkloadId wl : metered) if (!decode_meter(r, meters[wl], clock_.now())) return false;
      if (!decode_meter(r, total, clock_.now())) return false;
      std::uint32_t nd; if (!r.u32(nd) || nd > 100000) return false;
      for (std::uint32_t i = 0; i < nd; ++i) {
        std::uint64_t id, parent; std::uint8_t type; std::string name; bool physical;
        if (!r.u64(id) || !r.u8(type) || !r.u64(parent) || !r.str(name) || !r.bool_(physical)) return false;
        if (type > static_cast<std::uint8_t>(PowerDomainType::RESERVATION)) return false;
        domains.add(PowerDomainId::from_raw(id), static_cast<PowerDomainType>(type),
                    parent ? std::optional<PowerDomainId>(PowerDomainId::from_raw(parent)) : std::nullopt, name, physical);
      }
    } else {
      for (const auto& [wl, m] : meters) { (void)wl; if (m.total().is_positive()) total.add(m.total(), EnergyProvenance::UNKNOWN, clock_.now()); }
    }
    if (!r.at_end()) return false;  // trailing garbage in blob

    ReservationManager reservations;
    ReservationIndex index;
    std::uint64_t last_reservation = 0;
    for (const Reservation& rr : restored) {
      if (!reservations.restore(rr)) return false;        // duplicate id rejection
      index.add(rr.id, rr.budget, rr.workload, rr.state);
      last_reservation = std::max(last_reservation, rr.id.raw());
    }
    for (const ReservationId gone : reservations.forget_settled()) index.remove(gone);
    budgets.set_policy_generations(policy_gens);

    // Authority never goes back, and a restarted governor keeps its own boot id: the one in the
    // record belongs to the incarnation it replaces.
    ReservationId::advance_past(last_reservation);
    PolicyId::advance_past(p.id.raw());
    if (CoordinatorEpoch::from_raw(epoch) > authority_.epoch()) authority_.reset_epoch(CoordinatorEpoch::from_raw(epoch));
    if (!authority_.boot().is_valid()) authority_.set_boot(WorkerBootId::from_raw(boot));
    cfg_.epoch = authority_.epoch();
    cfg_.boot = authority_.boot();
    cfg_.node = NodeId::from_raw(node);
    policy_ = p;
    domains_ = std::move(domains);
    total_meter_ = total;
    authority_.set_policy(policy_.generation);
    budgets_ = std::move(budgets);
    reservations_ = std::move(reservations);
    res_index_ = std::move(index);
    workload_meter_ = std::move(meters);
    apply_policy_locked();
    // Recovered telemetry is not current.
    invalidate_live_telemetry_locked();
    return true;
  }

  static bool validate_budget_hierarchy(const BudgetManager& budgets) {
    for (const auto& b : budgets.snapshots()) {
      if (b.parent && b.parent->is_valid() && !budgets.has(*b.parent)) return false;
    }
    // cycle detection
    for (const auto& b : budgets.snapshots()) {
      std::optional<BudgetId> cur = b.parent;
      std::size_t guard = 0;
      while (cur && cur->is_valid()) {
        if (*cur == b.id) return false;   // cycle
        const auto st = budgets.snapshots();
        bool found = false;
        for (const auto& c : st) if (c.id == *cur) { found = true; cur = c.parent; break; }
        if (!found) break;
        if (++guard > 256) return false;
      }
    }
    return true;
  }

  void invalidate_live_telemetry_locked() {
    for (auto& [id, ds] : devices_) {
      (void)id; ds.latest.reset(); ds.last_observed = Timestamp();
      ds.obs_gen = ObservationGeneration(); ds.thermal.reset();
      ds.power_window.clear(); ds.hardware_cap.reset(); ds.burst.reset();
    }
  }

  // --- members ------------------------------------------------------------
  Clock& clock_;
  ControlBackend& backend_;
  GovernorConfig cfg_;
  mutable std::shared_mutex mu_;
  std::mutex save_mu_;
  PowerDomainTree domains_;
  BudgetManager budgets_;
  ReservationManager reservations_;
  ReservationIndex res_index_;
  PowerPolicy policy_;
  DecisionEngine engine_;
  AuthorityGate authority_;
  ChangeHistory history_;
  std::unordered_map<AcceleratorId, DeviceState> devices_;
  std::unordered_map<WorkloadId, EnergyMeter> workload_meter_;
  EnergyMeter total_meter_;
  EnergyWindowAccount energy_window_;
  AcceleratorId default_accel_ = AcceleratorId::from_raw(1);
};

}  // namespace pg
