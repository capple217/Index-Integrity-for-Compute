#include <cmath>
#include <cstdint>
#include <iostream>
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
  TwoSidedCusum(double up, double down) : w_up{up}, w_down{down} {}
  bool update(double z) {
    w_up = std::max(0.0, w_up + z - delta / 2);
    w_down = std::max(0.0, w_down - z - delta / 2);
    if (w_up >= h || w_down >= h)
      return true;
    return false;
  }

  double statistic() const override;
  void reset() override;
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

struct StepResult {
  int64_t t;
  double index_value;
  std::vector<Flag> flags;
  bool degraded;
};

std::vector<Quote> ingest(int64_t t, char *records) {
  std::vector<Quote> vec;
  auto file = open(records);
  // For each listing from a given provider:
  Quote q;
  // read file and fill Quote until step != t
  // If malformed row, reject output and logs them in vector instead
  vec.push_back(q);
  return vec;
}

double normalize(Quote &q) {
  double val = q.total_price / (q.num_gpus * q.hours);
  // Multiply val by the factor per contract type to reach the baseline
  // factors determined by Terms
  // take Log of price starting here instead of outside the function
  return std::log(val);
}

// seems to pick the upper median for even sizes
double median(std::vector<double> vec) {
  auto mid = vec.begin() + vec.size() / 2;
  std::nth_element(vec.begin(), mid, vec.end());
  return *mid;
}

std::vector<ProviderObs> panel(std::vector<Quote> &quotes, int N) {
  // hashmap may be replaced with vector iteration since ids are dense
  std::unordered_map<int, std::vector<double>> prices;
  for (const Quote &q : quotes) {
    prices[q.provider].push_back(normalize(q));
  }

  // take all quotes per provider and fill one ProviderObs with the median price
  // If one provider has no listing at time t, then present = false
  std::vector<ProviderObs> p(N);
  for (int i = 0; i < N; ++i) {
    ProviderObs obs;
    obs.provider = i;
    if (prices.find(i) != prices.end()) {
      obs.present = true;
      obs.records = (int)prices[i].size();
      obs.price = median(prices[i]);
    }
    p[i] = obs;
  }
  return p;
}

double consensus_center(std::vector<ProviderObs> &obs) {
  if (obs.empty())
    return 0.0;
  std::vector<double> vec;
  for (const auto &v : obs) {
    if (v.present)
      vec.push_back(v.price);
  }

  return median(vec);
}

double consensus_scale(double center, std::vector<ProviderObs> &obs) {
  std::vector<double> vec;
  for (const auto &v : obs) {
    // also need to check if !held[v.provider] so need to construct container
    // 'held'
    if (v.present)
      vec.push_back(std::fabs(v.price - center));
  }

  return 1.4826 * median(vec);
}

std::vector<double> residuals(std::vector<ProviderObs> &panel, double center,
                              double scale, int N) {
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

std::vector<int> update(State &state, std::vector<double> z) {
  // Detector update
  std::vector<int> alarms;
  for (int i = 0; i < state.det.size(); ++i) {
    bool alarm = state.det[i].update(z[i]);
    if (alarm) {
      alarms.push_back(i);
    } else if (state.status[i] == ProvState::Active) {
      state.steps_in[i]++;
      state.clean[i]++;
      state.last_good[i]++;
    }
  }

  return alarms;
}

// Probably need human oversight to manually consider moving a flagged status
// to held and then to dropped unless we instead just iterate s.t. after
// something is flagged twice consecutively, it is then held -> dropped;
void flag_providers(std::vector<int> &alarms, State &state, Config &cfg) {
  for (auto i : alarms) {
    if (state.status[i] == ProvState::Flagged) {
      if (++state.steps_in[i] >= cfg.confirm_steps) {
        state.steps_in[i] = 0;
        state.status[i] = ProvState::Held;
      }
    } else if (state.status[i] == ProvState::Active) {
      state.status[i] = ProvState::Flagged;
      state.steps_in[i] = 0;
    } else if (state.status[i] == ProvState::Held) {
      if (++state.steps_in[i] >= cfg.K) {
        state.steps_in[i] = 0;
        state.status[i] = ProvState::Dropped;
      }
    }
  }
}

// Fix adjusting state for providers that were marked flagged but
// were just really affected by market event
// Still have to consider how to tackle pre-existing flagged providers
// beforehand that now face a market event
void reset_detector(std::vector<int> &alarms, State &state, Config &cfg) {
  for (auto i : alarms) {
    if (state.status[i] == ProvState::Active) {
      state.steps_in[i]++;
      state.clean[i]++;
      state.last_good[i]++;
    }
  }
}

// Need to allow for held providers using last_good for up to K steps, otherwise
// leaving them out after those steps
// should also do a check for if counter >= 1/c
double aggregate(const std::vector<ProviderObs> &panel, const State &state) {
  double i = 0;
  int counter = 0;
  for (auto j = 0; j < panel.size(); ++j) {
    if (state.status[j] == ProvState::Active ||
        state.status[j] == ProvState::Flagged) {
      counter++;
    }
  }
  for (auto j = 0; j < panel.size(); ++j) {
    if (state.status[j] == ProvState::Active ||
        state.status[j] == ProvState::Flagged) {
      i += (1 / counter) * panel[j].price;
    }
  }

  return std::exp(i);
}

// For now, we return purely the index and when returned, we can see the state
// struct from the argument to see how each provider may be flagged, and other
// info like t
double process_step(int64_t t, char *records, State &state, const Config &cfg) {
  std::vector<Quote> vec = ingest(t, records);

  // Define N outside
  int N = state.det.size();
  auto panel_table = panel(vec, N);

  // Check if we're under config.min_providers here to see if we should
  // skip ahead to later steps aka define container 'config'

  // consensus
  double center = consensus_center(panel_table);
  // floor the spread: scale = max(scale, config.min_scale)
  double scale = consensus_scale(center, panel_table);

  // Check here for enough eligible providers using config
  // If not, mark the step degraded and skips upcoming steps

  // Residuals
  std::vector<double> z = residuals(panel_table, center, scale, N);

  // Run CUSUM update
  std::vector<int> alarms = update(state, z);

  // Market Event or Provider Issue
  if (alarms.size() < cfg.q * N) {
    flag_providers(alarms, state, cfg);
  } else {
    reset_detector(alarms, state, cfg);
  }

  double index = aggregate(panel_table, state);
  return index;
}

int main() {
  std::cout << "Hello World\n";
  return 0;
}
