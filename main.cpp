#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <vector>

// Starting off with psuedo-code for Index Integrity Checking function before
// initial implementation

/*
 * Each step costs O(N) for N providers, so it runs on a live feed/replayed
 * history alike
 *
 * Each stage is a functoin; each state is small and explicit
 *
 * One config struct
 *
 * Deterministic
 * */

typedef struct Config {
  double h;
  double delta;
  int min_providers;
  double min_scale;
  int confirm_steps; // if below, flagged to held
  int L;             // clean steps to go from flagged to active
  int K;             // held to dropped
  double q;          // market-event fraction
  double cap;        // aggregate cap
} Config;

enum class ProvState { Active, Flagged, Held, Dropped };

enum class Terms { on_demand, reserved, spot };

class Detector {
public:
  virtual ~Detector() = default;
  // feed one residual; return true on alarm
  virtual bool update(double z) = 0;
  virtual double statistic() const = 0;
  virtual void reset() = 0;
};

// behind an interface, so any other robust variant can be swapped in
class TwoSidedCusum : public Detector {
  double w_up, w_down;
  double delta, h; // from Config
public:
  TwoSidedCusum(double delta, double h)
      : w_up{0.0}, w_down{0.0}, delta{delta}, h{h} {}

  bool update(double z) override {
    w_up = std::max(0.0, w_up + z - delta / 2);
    w_down = std::max(0.0, w_down - z - delta / 2);
    return w_up >= h || w_down >= h;
  }

  double statistic() const override { return std::max(w_up, w_down); }

  void reset() override {
    w_up = 0.0;
    w_down = 0.0;
  }
};

typedef struct Quote {
  int provider; // dense id 0...N-1
  int64_t t;    // step index
  double total_price;
  int num_gpus;
  double hours;
  Terms terms;
} Quote;

typedef struct ProviderObs {
  int provider;
  double price;         // $/GPU-hour, baseline
  int records;          // count this step
  bool present = false; // false = missing
} ProviderObs;

struct State {
  std::vector<TwoSidedCusum> det; // One per provider
  std::vector<ProvState> status;  // One per provider
  std::vector<int> steps_in;      // steps spent in current status
  std::vector<int> clean;         // consecutive in-line steps
  std::vector<double> last_good;  // for carry-forward
  double last_index;
};

std::vector<Quote> ingest(int64_t t, const char *path) {
  // Simple version: rescans the file every step. Fine for replaying a few
  // weeks of data; read the file once in main if it gets slow.
  std::vector<Quote> vec;
  std::ifstream file(path);
  if (!file) {
    std::cerr << "ingest: cannot open " << path << "\n";
    return vec;
  }
  std::string line;
  int line_no = 0;
  while (std::getline(file, line)) {
    ++line_no;
    std::stringstream ss(line);
    std::string f[6];
    int n = 0;
    while (n < 6 && std::getline(ss, f[n], ','))
      ++n;
    try {
      if (n != 6)
        throw std::invalid_argument("wrong field count");
      int64_t row_t = std::stoll(f[0]);
      if (row_t != t)
        continue;
      Quote q;
      q.t = row_t;
      q.provider = std::stoi(f[1]);
      q.total_price = std::stod(f[2]);
      q.num_gpus = std::stoi(f[3]);
      q.hours = std::stod(f[4]);
      int terms = std::stoi(f[5]);
      if (terms < 0 || terms > 2)
        throw std::invalid_argument("bad terms");
      q.terms = static_cast<Terms>(terms);
      vec.push_back(q);
    } catch (const std::exception &e) {
      if (t == 0) // log each bad row once, not once per step
        std::cerr << "ingest: rejected line " << line_no << " (" << e.what()
                  << ")\n";
    }
  }
  return vec;
}

double normalize(const Quote &q) {
  if (q.num_gpus <= 0 || q.hours <= 0.0 || q.total_price <= 0.0)
    return std::numeric_limits<double>::quiet_NaN(); // unusable listing
  double val = q.total_price / (q.num_gpus * q.hours);
  // Baseline is on-demand. The other factors are placeholders until you
  // estimate them; move them into Config once they are real numbers.
  switch (q.terms) {
  case Terms::on_demand:
    break;
  case Terms::reserved:
    val *= 1.0;
    break;
  case Terms::spot:
    val *= 1.0;
    break;
  }
  return std::log(val);
}

double median(std::vector<double> vec) {
  if (vec.empty())
    return std::numeric_limits<double>::quiet_NaN();
  auto mid = vec.begin() + vec.size() / 2; // upper median for even sizes
  std::nth_element(vec.begin(), mid, vec.end());
  return *mid;
}

std::vector<ProviderObs> panel(const std::vector<Quote> &quotes, int N) {
  std::vector<std::vector<double>> prices(N); // ids are dense: index = id
  for (const Quote &q : quotes) {
    if (q.provider < 0 || q.provider >= N)
      continue; // unknown provider id
    double p = normalize(q);
    if (std::isfinite(p))
      prices[q.provider].push_back(p);
  }

  std::vector<ProviderObs> p(N);
  for (int i = 0; i < N; ++i) {
    p[i].provider = i;
    p[i].records = (int)prices[i].size();
    p[i].price = std::numeric_limits<double>::quiet_NaN();
    if (!prices[i].empty()) {
      p[i].present = true;
      p[i].price = median(prices[i]);
    }
  }
  return p;
}

// Returns NaN when fewer than cfg.min_providers are eligible: degraded step.
double consensus_center(const std::vector<ProviderObs> &obs, const State &state,
                        const Config &cfg) {
  std::vector<double> vec;
  for (const auto &v : obs) {
    ProvState s = state.status[v.provider];
    if (v.present && (s == ProvState::Active || s == ProvState::Flagged))
      vec.push_back(v.price);
  }
  if ((int)vec.size() < cfg.min_providers)
    return std::numeric_limits<double>::quiet_NaN();
  return median(vec);
}

double consensus_scale(double center, const std::vector<ProviderObs> &obs,
                       const State &state, const Config &cfg) {
  std::vector<double> vec;
  for (const auto &v : obs) {
    ProvState s = state.status[v.provider];
    if (v.present && (s == ProvState::Active || s == ProvState::Flagged))
      vec.push_back(std::fabs(v.price - center));
  }
  return std::max(1.4826 * median(vec), cfg.min_scale);
}

std::vector<double> residuals(const std::vector<ProviderObs> &panel,
                              const double center, const double scale,
                              const int N) {
  std::vector<double> vec(N);
  for (int i = 0; i < N; ++i) {
    if (panel[i].present) {
      vec[i] = ((panel[i].price - center) / scale);
    } else {
      vec[i] = std::numeric_limits<double>::quiet_NaN();
    }
  }

  return vec;
}

std::vector<int> update(State &state, const std::vector<double> z) {
  std::vector<int> alarms;
  for (int i = 0; i < (int)state.det.size(); ++i) {
    if (std::isnan(z[i]) || state.status[i] == ProvState::Dropped)
      continue; // missing this step: leave its evidence untouched
    if (state.det[i].update(z[i]))
      alarms.push_back(i);
  }
  return alarms;
}

// A step is "in line" when present, not alarming, and |z| < delta/2: small
// enough that it pushes both CUSUM sums down.
void flag_providers(const std::vector<int> &alarms, State &state,
                    const Config &cfg, const std::vector<ProviderObs> &panel,
                    const std::vector<double> &z) {
  int N = (int)state.status.size();
  std::vector<bool> alarm(N, false);
  for (int i : alarms)
    alarm[i] = true;

  for (int i = 0; i < N; ++i) {
    ProvState &s = state.status[i];
    if (s == ProvState::Dropped)
      continue;

    state.steps_in[i]++;
    bool in_line =
        panel[i].present && !alarm[i] && std::fabs(z[i]) < cfg.delta / 2;
    state.clean[i] = in_line ? state.clean[i] + 1 : 0;
    if (in_line && (s == ProvState::Active || s == ProvState::Flagged))
      state.last_good[i] = panel[i].price;

    switch (s) {
    case ProvState::Active:
      if (alarm[i]) {
        s = ProvState::Flagged;
        state.steps_in[i] = 0;
      }
      break;
    case ProvState::Flagged:
      if (!alarm[i]) {
        s = ProvState::Active; // alarm went quiet: cleared
        state.steps_in[i] = 0;
      } else if (state.steps_in[i] >= cfg.confirm_steps) {
        s = ProvState::Held; // alarm persisted: confirmed
        state.steps_in[i] = 0;
      }
      break;
    case ProvState::Held:
      if (state.clean[i] >= cfg.L) {
        s = ProvState::Active; // back in line for L steps
        state.steps_in[i] = 0;
        state.det[i].reset();
      } else if (state.steps_in[i] > cfg.K) {
        s = ProvState::Dropped;
      }
      break;
    case ProvState::Dropped:
      break;
    }
  }
}

void reset_detector(State &state) {
  for (int i = 0; i < (int)state.det.size(); ++i) {
    if (state.status[i] != ProvState::Dropped)
      state.det[i].reset();
  }
}

double aggregate(const std::vector<ProviderObs> &panel, const State &state,
                 const Config &cfg) {
  double sum = 0.0;
  int count = 0;
  for (int j = 0; j < (int)panel.size(); ++j) {
    ProvState s = state.status[j];
    bool counted = s == ProvState::Active || s == ProvState::Flagged;
    double p = std::numeric_limits<double>::quiet_NaN();
    if (counted && panel[j].present)
      p = panel[j].price;
    else if (counted || (s == ProvState::Held && state.steps_in[j] <= cfg.K))
      p = state.last_good[j]; // carry forward
    if (std::isfinite(p)) {
      sum += p;
      ++count;
    }
  }
  int min_count = (int)std::ceil(1.0 / cfg.cap - 1e-9);
  if (count == 0 || count < min_count)
    return std::numeric_limits<double>::quiet_NaN(); // cap cannot hold
  return std::exp(sum / count);
}

double process_step(int64_t t, const char *path, State &state,
                    const Config &cfg) {
  int N = (int)state.det.size();
  std::vector<Quote> quotes = ingest(t, path);
  std::vector<ProviderObs> obs = panel(quotes, N);

  double center = consensus_center(obs, state, cfg);
  if (std::isnan(center))
    return state.last_index; // degraded: too few eligible providers

  double scale = consensus_scale(center, obs, state, cfg);
  std::vector<double> z = residuals(obs, center, scale, N);
  std::vector<int> alarms = update(state, z);

  int eligible = 0, k = 0;
  for (int i = 0; i < N; ++i) {
    ProvState s = state.status[i];
    if (obs[i].present && (s == ProvState::Active || s == ProvState::Flagged))
      ++eligible;
  }
  for (int i : alarms) {
    ProvState s = state.status[i];
    if (s == ProvState::Active || s == ProvState::Flagged)
      ++k;
  }

  if (k > 0 && k >= cfg.q * eligible) {
    reset_detector(state);                  // market event: flag no one
    flag_providers({}, state, cfg, obs, z); // bookkeeping still runs
  } else {
    flag_providers(alarms, state, cfg, obs, z);
  }

  double index = aggregate(obs, state, cfg);
  if (std::isnan(index))
    return state.last_index; // degraded: cap cannot hold
  state.last_index = index;
  return index;
}

int main(int argc, char **argv) {
  if (argc != 4) {
    std::cerr << "usage: integrity <quotes.csv> <num_providers> <num_steps>\n";
    return 1;
  }
  const char *path = argv[1];
  int N = std::stoi(argv[2]);
  int64_t T = std::stoll(argv[3]);

  Config cfg;
  cfg.h = 5.0;
  cfg.delta = 1.0;
  cfg.min_providers = 3;
  cfg.min_scale = 0.01; // log units: about 1%
  cfg.confirm_steps = 3;
  cfg.L = 5;
  cfg.K = 10;
  cfg.q = 0.5;
  cfg.cap = 0.2;

  State state;
  state.det.assign(N, TwoSidedCusum(cfg.delta, cfg.h));
  state.status.assign(N, ProvState::Active);
  state.steps_in.assign(N, 0);
  state.clean.assign(N, 0);
  state.last_good.assign(N, std::numeric_limits<double>::quiet_NaN());
  state.last_index = std::numeric_limits<double>::quiet_NaN();

  // Output per step: t, index, then each provider's status
  // (0 Active, 1 Flagged, 2 Held, 3 Dropped)
  for (int64_t t = 0; t < T; ++t) {
    double index = process_step(t, path, state, cfg);
    std::cout << t << "," << index;
    for (int j = 0; j < N; ++j)
      std::cout << "," << (int)state.status[j];
    std::cout << "\n";
  }
  return 0;
}
