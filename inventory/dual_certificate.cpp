// Independent lower-bound certificate for stock reassignment with a fixed wave plan.
// The executable never modifies the supplied feasible allocation.
#define SHEIN_INVENTORY_EMBEDDED
#include "inventory_swap.cpp"
#include <cmath>

namespace dual {
constexpr int Scale = 16;
static Integer ceil_seconds(Integer scaled) {
    return scaled / Scale + (scaled % Scale > 0);
}
using Key = std::uint64_t;
Key node_key(int group, int loc) {
    return (static_cast<Key>(group) << 32) | static_cast<unsigned>(loc);
}
struct Unit {
    int location, incumbent_group;
};
struct Market {
    int n, group_count, location_count, unit_offset, capacity_offset, cell_offset, finish;
};
struct Cell {
    int node, capacity, price = 0, flow = 0;
};
struct Task {
    int begin, end, final_left, finish;
    bool forced, safe;
};
struct Point {
    int loc, left, edge_begin;
    bool can_start;
};
struct DualValue {
    Integer scaled, route_part, transport_part;
    double norm;
    int violated;
};

class Certificate {
  public:
    Certificate(const Data& dataset, const Schedule& plan) : data(dataset) {
        route_by_finish.resize(plan.finishes.values.size());
        transport_by_finish.resize(route_by_finish.size());
        std::vector<int> order(data.stocks.size());
        std::iota(order.begin(), order.end(), 0);
        const auto time_of = [&](int i) { return plan.group_finish[data.stocks[i].original_group]; };
        std::sort(order.begin(), order.end(), [&](int i, int j) {
            return std::tuple(time_of(i), data.stocks[i].sku, i) <
                   std::tuple(time_of(j), data.stocks[j].sku, j);
        });
        std::vector<Key> possible, cell_keys;
        std::vector<HitInterval> forced;
        std::vector<int> groups, locations, quota(plan.group_finish.size()),
            local_group(plan.group_finish.size());
        std::vector<int> unique, supply;
        possible.reserve(data.stocks.size() * 2);
        forced.reserve(data.stocks.size());
        for (int first = 0; first < static_cast<int>(order.size());) {
            int end = first + 1;
            const int owner = order[first];
            while (end < static_cast<int>(order.size()) && time_of(order[end]) == time_of(owner) &&
                   data.stocks[order[end]].sku == data.stocks[owner].sku)
                ++end;
            groups.clear();
            locations.clear();
            for (int t = first; t < end; ++t) {
                const Stock& x = data.stocks[order[t]];
                if (quota[x.original_group]++ == 0)
                    groups.push_back(x.original_group);
                locations.push_back(x.location);
            }
            std::sort(groups.begin(), groups.end());
            std::sort(locations.begin(), locations.end());
            unique.clear();
            supply.clear();
            for (int loc : locations) {
                if (unique.empty() || unique.back() != loc) {
                    unique.push_back(loc);
                    supply.push_back(0);
                }
                ++supply.back();
            }
            int n = end - first, ng = static_cast<int>(groups.size()), nl = static_cast<int>(unique.size());
            const bool priced = ng > 1 && nl > 1;
            if (priced)
                markets.push_back({n, ng, nl, static_cast<int>(units.size()),
                                   static_cast<int>(capacities.size()), static_cast<int>(cells.size()),
                                   time_of(owner)});
            for (int j = 0; j < ng; ++j) {
                const int g = groups[j], c = quota[g];
                local_group[g] = j;
                if (priced)
                    capacities.push_back(c);
                for (int l = 0; l < nl; ++l) {
                    Key k = node_key(g, unique[l]);
                    possible.push_back(k);
                    if (priced) {
                        cell_keys.push_back(k);
                        cells.push_back({-1, std::min(supply[l], c)});
                    }
                }
                for (int l = 0; l < c; ++l) {
                    int a = locations[l], b = locations[l + n - c];
                    if (data.locations[a].zone == data.locations[b].zone)
                        forced.push_back({g, a, b});
                }
            }
            if (priced)
                for (int t = first; t < end; ++t) {
                    const Stock& stock = data.stocks[order[t]];
                    int l = static_cast<int>(
                        std::lower_bound(unique.begin(), unique.end(), stock.location) - unique.begin());
                    units.push_back({l, local_group[stock.assigned_group]});
                }
            for (int g : groups)
                quota[g] = 0;
            first = end;
        }
        std::sort(possible.begin(), possible.end());
        possible.erase(std::unique(possible.begin(), possible.end()), possible.end());
        for (size_t i = 0; i < cell_keys.size(); ++i) {
            auto it = std::lower_bound(possible.begin(), possible.end(), cell_keys[i]);
            require(it != possible.end() && *it == cell_keys[i], "Missing dual route node");
            cells[i].node = static_cast<int>(it - possible.begin());
        }
        std::sort(forced.begin(), forced.end(), [](const HitInterval& a, const HitInterval& b) {
            return std::tie(a.group, a.last, a.first) < std::tie(b.group, b.last, b.first);
        });
        std::vector<bool> unsafe;
        for (const auto& loc : data.locations) {
            if (static_cast<size_t>(loc.zone) >= unsafe.size())
                unsafe.resize(loc.zone + 1);
            if (loc.shelf > loc.aisle_end)
                unsafe[loc.zone] = true;
        }
        size_t req_start = 0;
        points.reserve(possible.size());
        for (int first = 0; first < static_cast<int>(possible.size());) {
            const int g = static_cast<int>(possible[first] >> 32);
            const int z = data.locations[static_cast<unsigned>(possible[first])].zone;
            int end = first + 1;
            while (end < static_cast<int>(possible.size()) && static_cast<int>(possible[end] >> 32) == g &&
                   data.locations[static_cast<unsigned>(possible[end])].zone == z)
                ++end;
            auto req_end = req_start;
            while (req_end < forced.size() && forced[req_end].group == g &&
                   data.locations[forced[req_end].last].zone == z)
                ++req_end;
            const bool mandatory = req_end != req_start;
            int start_bound = NoLocation, left = first;
            for (int j = first; j < end; ++j) {
                int loc = static_cast<unsigned>(possible[j]);
                while (req_start < req_end && forced[req_start].last < loc)
                    start_bound = std::max(start_bound, forced[req_start++].first);
                while (static_cast<int>(static_cast<unsigned>(possible[left])) < start_bound)
                    ++left;
                int edge_begin = static_cast<int>(edge_costs.size());
                if (!unsafe[z] && j - left <= 256) {
                    for (int i = left; i < j; ++i) {
                        int d = distance(data.locations[static_cast<unsigned>(possible[i])],
                                         data.locations[loc]);
                        require(d >= 0, "Expected nonnegative distance in safe zone");
                        edge_costs.push_back(d);
                    }
                } else {
                    edge_begin = -1;
                    if (!unsafe[z])
                        ++relaxed_nodes;
                }
                points.push_back({loc, left, edge_begin, start_bound == NoLocation});
            }
            while (req_start < req_end)
                start_bound = std::max(start_bound, forced[req_start++].first);
            while (static_cast<int>(static_cast<unsigned>(possible[left])) < start_bound)
                ++left;
            tasks.push_back({first, end, left, plan.group_finish[g], mandatory, !unsafe[z]});
            first = end;
        }
        require(req_start == forced.size(), "Unlinked route interval");
        rewards.resize(points.size());
        dp.resize(points.size());
        parent.resize(points.size());
        selected.resize(points.size());
    }

    // For every group g, SKU s and physical location l, a legal stock flow
    // satisfies f_slg <= min(supply_sl, quota_sg) * y_gl. Nonnegative integer
    // prices multiply these necessary inequalities; costs are in 1/16 seconds.
    DualValue evaluate() {
        std::fill(rewards.begin(), rewards.end(), Integer{0});
        std::fill(selected.begin(), selected.end(), 0);
        for (auto& x : cells) {
            rewards[x.node] += static_cast<Integer>(x.price) * x.capacity;
            x.flow = 0;
        }
        Integer route = route_optimum(), transport = transport_optimum();
        double norm = 0;
        int violated = 0;
        for (const auto& x : cells) {
            const int residual = x.flow - x.capacity * selected[x.node];
            if (residual > 0)
                ++violated;
            if (x.price != 0 || residual > 0) {
                double normalized = static_cast<double>(residual) / x.capacity;
                norm += normalized * normalized;
            }
        }
        return {route + transport, route, transport, norm, violated};
    }
    void step(double factor) {
        for (auto& x : cells) {
            int residual = x.flow - x.capacity * selected[x.node];
            int increment = static_cast<int>(
                std::llround(factor * residual / (static_cast<double>(x.capacity) * x.capacity)));
            x.price = std::max(0, x.price + increment);
        }
    }
    std::vector<int> prices() const {
        std::vector<int> out;
        out.reserve(cells.size());
        for (const auto& x : cells)
            out.push_back(x.price);
        return out;
    }
    void set_prices(const std::vector<int>& p) {
        require(p.size() == cells.size(), "Dual price dimensions do not match this problem");
        for (size_t i = 0; i < p.size(); ++i) {
            require(p[i] >= 0, "Negative dual price");
            cells[i].price = p[i];
        }
    }
    size_t node_count() const { return points.size(); }
    size_t price_count() const { return cells.size(); }
    size_t market_count() const { return markets.size(); }
    Integer phase_value(size_t finish) const {
        return route_by_finish[finish] + transport_by_finish[finish];
    }
    Integer phase_route(size_t finish) const { return route_by_finish[finish]; }
    Integer phase_transport(size_t finish) const { return transport_by_finish[finish]; }
    void save_phase_prices(std::vector<int>& saved, const std::vector<bool>& improved) const {
        saved.resize(cells.size());
        for (const auto& m : markets)
            if (improved[m.finish]) {
                const int stop = m.cell_offset + m.group_count * m.location_count;
                for (int i = m.cell_offset; i < stop; ++i)
                    saved[i] = cells[i].price;
            }
    }
    size_t relaxed_nodes = 0;

  private:
    const Data& data;
    std::vector<Market> markets;
    std::vector<Unit> units;
    std::vector<int> capacities, edge_costs;
    std::vector<Cell> cells;
    std::vector<Point> points;
    std::vector<Task> tasks;
    std::vector<Integer> rewards, dp;
    std::vector<Integer> route_by_finish, transport_by_finish;
    std::vector<int> parent, queue;
    std::vector<unsigned char> selected;

    Integer route_optimum() {
        Integer total = 0;
        std::fill(route_by_finish.begin(), route_by_finish.end(), 0);
        constexpr Integer inf = std::numeric_limits<Integer>::max() / 4;
        for (const auto& task : tasks) {
            if (!task.safe) {
                Integer contribution = task.forced ? Scale : 0;
                for (int j = task.begin; j < task.end; ++j) {
                    contribution -= rewards[j];
                    selected[j] = 1;
                }
                total += contribution;
                route_by_finish[task.finish] += contribution;
                continue;
            }
            queue.resize(task.end - task.begin);
            int front = 0, back = 0;
            for (int j = task.begin; j < task.end; ++j) {
                const auto& p = points[j];
                while (front < back && queue[front] < p.left)
                    ++front;
                Integer best = p.can_start ? 60 * Scale : inf;
                int prior = -1;
                if (p.edge_begin < 0) {
                    if (front < back && dp[queue[front]] <= best) {
                        prior = queue[front];
                        best = dp[prior];
                    }
                } else {
                    for (int i = p.left, edge = p.edge_begin; i < j; ++i, ++edge) {
                        Integer cost = dp[i] + static_cast<Integer>(Scale) * edge_costs[edge];
                        if (cost <= best) {
                            best = cost;
                            prior = i;
                        }
                    }
                }
                require(best < inf, "Dual route problem is infeasible");
                dp[j] = best - rewards[j];
                parent[j] = prior;
                while (front < back && dp[queue[back - 1]] >= dp[j])
                    --back;
                queue[back++] = j;
            }
            Integer best = task.forced ? inf : 0;
            int last = -1;
            for (int j = task.final_left; j < task.end; ++j) {
                if (dp[j] <= best) {
                    best = dp[j];
                    last = j;
                }
            }
            require(best < inf, "Dual route has no end");
            total += best;
            route_by_finish[task.finish] += best;
            for (int j = last; j >= 0; j = parent[j])
                selected[j] = 1;
        }
        return total;
    }

    Integer transport_optimum() {
        Integer total = 0;
        std::fill(transport_by_finish.begin(), transport_by_finish.end(), 0);
        std::vector<int> order, chosen, seats, owner, previous;
        std::vector<Integer> u, v, best;
        std::vector<unsigned char> seen;
        for (const auto& m : markets) {
            const int n = m.n, ng = m.group_count, nl = m.location_count;
            const Unit* unit = units.data() + m.unit_offset;
            Cell* cell = cells.data() + m.cell_offset;
            auto cost = [&](int row, int g) { return cell[g * nl + unit[row].location].price; };
            chosen.resize(n);
            if (ng == 2) {
                order.resize(n);
                std::iota(order.begin(), order.end(), 0);
                const int quota = capacities[m.capacity_offset];
                std::nth_element(order.begin(), order.begin() + quota, order.end(), [&](int a, int b) {
                    return std::tuple(cost(a, 0) - cost(a, 1), unit[a].incumbent_group != 0, a) <
                           std::tuple(cost(b, 0) - cost(b, 1), unit[b].incumbent_group != 0, b);
                });
                for (int i = 0; i < n; ++i)
                    chosen[order[i]] = i < quota ? 0 : 1;
            } else {
                // Unit transportation with duplicated group seats. All arcs are allowed.
                seats.clear();
                seats.push_back(-1);
                for (int g = 0; g < ng; ++g)
                    seats.insert(seats.end(), capacities[m.capacity_offset + g], g);
                u.assign(n + 1, 0);
                v.assign(n + 1, 0);
                owner.assign(n + 1, 0);
                previous.resize(n + 1);
                for (int row = 1; row <= n; ++row) {
                    owner[0] = row;
                    best.assign(n + 1, std::numeric_limits<Integer>::max() / 4);
                    seen.assign(n + 1, 0);
                    int j = 0;
                    do {
                        seen[j] = 1;
                        int r = owner[j], next = 0;
                        Integer change = std::numeric_limits<Integer>::max() / 4;
                        for (int k = 1; k <= n; ++k)
                            if (!seen[k]) {
                                Integer x = cost(r - 1, seats[k]) - u[r] - v[k];
                                if (x < best[k]) {
                                    best[k] = x;
                                    previous[k] = j;
                                }
                                if (best[k] < change) {
                                    change = best[k];
                                    next = k;
                                }
                            }
                        for (int k = 0; k <= n; ++k) {
                            if (seen[k]) {
                                u[owner[k]] += change;
                                v[k] -= change;
                            } else
                                best[k] -= change;
                        }
                        j = next;
                    } while (owner[j] != 0);
                    do {
                        int prior = previous[j];
                        owner[j] = owner[prior];
                        j = prior;
                    } while (j != 0);
                }
                for (int j = 1; j <= n; ++j)
                    chosen[owner[j] - 1] = seats[j];
                for (int i = 1; i <= n; ++i)
                    for (int j = 1; j <= n; ++j) {
                        Integer slack = cost(i - 1, seats[j]) - u[i] - v[j];
                        require(slack >= 0 && (owner[j] != i || slack == 0),
                                "Invalid transport optimality potentials");
                    }
            }
            Integer minimum = 0, feasible = 0;
            for (int k = 0; k < n; ++k) {
                minimum += cost(k, chosen[k]);
                feasible += cost(k, unit[k].incumbent_group);
            }
            require(minimum <= feasible, "Dual transport did not dominate the feasible incumbent");
            total += minimum;
            transport_by_finish[m.finish] += minimum;
            const bool tie = minimum == feasible;
            for (int k = 0; k < n; ++k) {
                int g = tie ? unit[k].incumbent_group : chosen[k];
                ++cell[g * nl + unit[k].location].flow;
            }
        }
        return total;
    }
};

static void save_prices(const fs::path& path, const std::vector<int>& prices) {
    std::ofstream f(path, std::ios::binary);
    require(f.good(), "Cannot save dual certificate");
    f.write("F1DUAL01", 8);
    write_binary(f, static_cast<std::uint64_t>(prices.size()));
    f.write(reinterpret_cast<const char*>(prices.data()), prices.size() * sizeof(int));
    f.close();
    require(!f.fail(), "Dual price write failed");
}
static std::vector<int> read_prices(const fs::path& path, size_t expected) {
    std::ifstream f(path, std::ios::binary);
    std::array<char, 8> magic{};
    read_binary(f, magic);
    std::uint64_t n = 0;
    read_binary(f, n);
    require(std::string_view(magic.data(), magic.size()) == "F1DUAL01" && n == expected,
            "Unknown dual price file or incorrect size");
    std::vector<int> p(n);
    f.read(reinterpret_cast<char*>(p.data()), p.size() * sizeof(int));
    require(f.good() && f.peek() == std::char_traits<char>::eof(),
            "Incomplete or oversized dual price file");
    return p;
}

static int run_certificate(const std::vector<std::string>& a) {
    require(a.size() == 9, "usage: dual_certificate SOURCE WAVES MAP OUTPUT_DIR ROUNDS CACHE_OR_DASH "
                           "VERIFY_PRICES_OR_DASH STEP_PERCENT");
    auto started = Clock::now();
    auto schedule = read_schedule(fs::u8path(a[2]));
    Data data;
    Score fixed;
    if (a[6] != "-" && fs::is_regular_file(fs::u8path(a[6]))) {
        data = load_input_cache(fs::u8path(a[6]), schedule, fixed);
    } else {
        data = read_data(fs::u8path(a[1]), schedule);
        fixed = sorted_score(data.fixed, data.locations);
        std::vector<FixedVisit>().swap(data.fixed);
    }
    if (a[3] != "-")
        resume_mapping(data, schedule, fs::u8path(a[3]));
    const auto clocks = schedule.finishes.ordered_by_id();
    std::vector<Score> feasible_phase(clocks.size());
    Score variable;
    {
        std::vector<std::vector<FixedVisit>> visits(clocks.size());
        for (const auto& x : data.stocks)
            visits[schedule.group_finish[x.assigned_group]].push_back({x.assigned_group, x.location});
        for (size_t k = 0; k < clocks.size(); ++k) {
            feasible_phase[k] = sorted_score(visits[k], data.locations);
            variable.seconds += feasible_phase[k].seconds;
            variable.tasks += feasible_phase[k].tasks;
        }
    }
    Certificate cert(data, schedule);
    const int iterations = parse_int(a[5]);
    const bool verify = a[7] != "-";
    require(iterations > 0 && (!verify || iterations == 1), "Verify mode requires a single evaluation");
    const auto out = fs::u8path(a[4]);
    fs::create_directories(out);
    if (verify)
        cert.set_prices(read_prices(fs::u8path(a[7]), cert.price_count()));
    const Integer upper_scaled = variable.seconds * Scale;
    double multiplier = parse_int(a[8]) / 100.0;
    require(multiplier > 0 && multiplier <= 2, "Step percentage must be in 1..200");
    Integer best = std::numeric_limits<Integer>::min();
    std::vector<int> best_prices;
    std::vector<Integer> best_phase(clocks.size(), std::numeric_limits<Integer>::min());
    std::vector<int> best_phase_round(clocks.size(), -1);
    int best_round = -1, stale = 0;
    std::ofstream trace(out / "dual_trace.csv");
    trace << "round,dual_type2_scaled,best_type2_scaled,route_scaled,transport_scaled,violated_cells,step_"
             "scaled\n";
    std::cerr << "dual model groups=" << schedule.groups.values.size() << " markets=" << cert.market_count()
              << " priced_cells=" << cert.price_count() << " possible_points=" << cert.node_count()
              << " start=" << elapsed(started) << "s\n";
    for (int it = 0; it < iterations; ++it) {
        const auto value = cert.evaluate();
        require(value.scaled <= upper_scaled, "Dual lower bound exceeded a verified feasible solution");
        std::vector<bool> improved(clocks.size());
        bool any = false;
        for (size_t k = 0; k < clocks.size(); ++k) {
            const Integer local = cert.phase_value(k);
            require(local <= feasible_phase[k].seconds * Scale,
                    "A period certificate exceeded its feasible inventory route");
            if (local > best_phase[k]) {
                best_phase[k] = local;
                best_phase_round[k] = it;
                improved[k] = true;
                any = true;
            }
        }
        if (any) {
            cert.save_phase_prices(best_prices, improved);
            best = std::accumulate(best_phase.begin(), best_phase.end(), Integer{0});
            best_round = it;
            stale = 0;
        } else
            ++stale;
        if (stale >= 6 && multiplier > 0.04) {
            multiplier *= 0.70;
            stale = 0;
        }
        const double step =
            value.norm > 0
                ? std::clamp(multiplier * static_cast<double>(upper_scaled - value.scaled) / value.norm,
                             0.5, 80.0 * Scale)
                : 0;
        trace << it << ',' << value.scaled << ',' << best << ',' << value.route_part << ','
              << value.transport_part << ',' << value.violated << ',' << step << '\n';
        if (it == 0 || (it + 1) % 10 == 0 || it + 1 == iterations)
            std::cerr << "round " << it << " best total lower=" << fixed.seconds + ceil_seconds(best)
                      << " feasible=" << fixed.seconds + variable.seconds << " elapsed=" << elapsed(started)
                      << "s\n";
        if (!verify && step > 0 && it + 1 < iterations)
            cert.step(step);
    }
    cert.set_prices(best_prices);
    const auto check = cert.evaluate();
    require(check.scaled == best, "Frozen dual multiplier replay differs");
    Integer independently_rounded = fixed.seconds;
    for (size_t k = 0; k < clocks.size(); ++k) {
        require(cert.phase_value(k) == best_phase[k], "Merged period multiplier replay differs");
        independently_rounded += ceil_seconds(best_phase[k]);
    }
    if (!verify)
        save_prices(out / "prices.bin", best_prices);
    const auto lower = fixed.seconds + ceil_seconds(best);
    std::ofstream json(out / "dual_result.json");
    json << "{\n  \"feasible_seconds\": " << fixed.seconds + variable.seconds
         << ", \"lower_bound_total_seconds\": " << lower << ", \"lower_bound_type_2_scaled\": " << best
         << ", \"scale\": " << Scale << ", \"route_subproblem_scaled\": " << check.route_part
         << ", \"transport_subproblem_scaled\": " << check.transport_part
         << ", \"fixed_type_1_seconds\": " << fixed.seconds << ", \"best_round_zero_based\": " << best_round
         << ", \"rounds\": " << iterations << ", \"priced_cells\": " << cert.price_count()
         << ", \"sku_hour_markets\": " << cert.market_count()
         << ", \"possible_group_locations\": " << cert.node_count()
         << ", \"optimistic_zero_cost_nodes\": " << cert.relaxed_nodes
         << ", \"certificate_recalculated\": true, \"elapsed_seconds\": " << elapsed(started)
         << ", \"separately_rounded_lower_bound_total_seconds\": " << independently_rounded
         << ", \"periods\": [\n";
    for (size_t k = 0; k < clocks.size(); ++k) {
        json << "    {\"finish\": " << std::quoted(clocks[k])
             << ", \"type_2_feasible_seconds\": " << feasible_phase[k].seconds
             << ", \"route_scaled\": " << cert.phase_route(k)
             << ", \"transport_scaled\": " << cert.phase_transport(k)
             << ", \"type_2_lower_scaled\": " << best_phase[k]
             << ", \"type_2_lower_seconds\": " << ceil_seconds(best_phase[k])
             << ", \"best_round_zero_based\": " << best_phase_round[k] << "}"
             << (k + 1 == clocks.size() ? "" : ",") << '\n';
    }
    json << "  ]\n}\n";
    return 0;
}
} // namespace dual

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        auto utf = fs::path(argv[i]).u8string();
        args.emplace_back(reinterpret_cast<const char*>(utf.data()), utf.size());
    }
#else
int main(int argc, char** argv) {
    std::vector<std::string> args(argv, argv + argc);
#endif
    try {
        return dual::run_certificate(args);
    } catch (const std::exception& e) {
        std::cerr << "dual certificate failed: " << e.what() << "\n";
        return 1;
    }
}
