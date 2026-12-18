// SHEIN F1 inventory allocation. All paths are private, local inputs or outputs.
// Build with a C++20 compiler. run_inventory.py compiles and records provenance.
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using Integer = std::int64_t;
using Clock = std::chrono::steady_clock;
constexpr int NoLocation = -1;

static void require(bool condition, std::string_view message) {
    if (!condition)
        throw std::runtime_error(std::string(message));
}

static std::vector<std::string> split_csv(std::string line) {
    if (line.starts_with("\xEF\xBB\xBF"))
        line.erase(0, 3);
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    std::vector<std::string> fields(1);
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                fields.back().push_back('"');
                ++i;
            } else
                quoted = !quoted;
        } else if (!quoted && c == ',')
            fields.emplace_back();
        else
            fields.back().push_back(c);
    }
    require(!quoted, "Malformed wave-CSV quoting");
    return fields;
}

class Names {
  public:
    int intern(std::string_view name) {
        auto [it, inserted] = values.try_emplace(std::string(name), static_cast<int>(values.size()));
        return it->second;
    }
    std::vector<std::string> ordered_by_id() const {
        std::vector<std::string> result(values.size());
        for (const auto& [name, id] : values)
            result[id] = name;
        return result;
    }
    std::unordered_map<std::string, int> values;
};

struct Schedule {
    Names waves, groups, finishes;
    std::vector<int> wave_group, group_finish;
};

static Schedule read_schedule(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "Cannot open wave assignment");
    std::string line;
    std::getline(input, line);
    const auto header = split_csv(line);
    const auto column = [&](const std::string& key) {
        auto it = std::find(header.begin(), header.end(), key);
        require(it != header.end(), "Missing wave assignment column " + key);
        return static_cast<size_t>(it - header.begin());
    };
    const auto wave_column = column("wellen_code");
    const auto group_column = column("group");
    const auto finish_column = column("group_finish_time");
    Schedule plan;
    while (std::getline(input, line)) {
        if (line.empty() || line == "\r")
            continue;
        auto fields = split_csv(line);
        require(fields.size() == header.size(), "Malformed wave assignment row");
        int wave = plan.waves.intern(fields[wave_column]);
        int group = plan.groups.intern(fields[group_column]);
        int finish = plan.finishes.intern(fields[finish_column]);
        require(wave == static_cast<int>(plan.wave_group.size()), "Duplicate wave");
        plan.wave_group.push_back(group);
        if (group == static_cast<int>(plan.group_finish.size()))
            plan.group_finish.push_back(finish);
        require(plan.group_finish[group] == finish, "A group has inconsistent finish times");
    }
    require(!plan.wave_group.empty(), "No waves found");
    return plan;
}

static int parse_int(std::string_view field) {
    int value = 0;
    auto result = std::from_chars(field.data(), field.data() + field.size(), value);
    require(result.ec == std::errc() && result.ptr == field.data() + field.size(), "Malformed integer");
    return value;
}

static int two_digits(std::string_view name) {
    if (name.size() < 2 || name[0] < '0' || name[0] > '9' || name[1] < '0' || name[1] > '9')
        return -1;
    return (name[0] - '0') * 10 + (name[1] - '0');
}

struct CoordinateKey {
    int zone, middle, cell;
    bool operator==(const CoordinateKey&) const = default;
};
struct CoordinateHash {
    size_t operator()(const CoordinateKey& key) const {
        return (static_cast<size_t>(key.zone) * 1000003ULL + key.middle) * 1000033ULL + key.cell;
    }
};
struct Location {
    int zone, aisle, shelf, column, aisle_end;
};
struct Stock {
    std::array<char, 20> id{}; // Preserve the literal 19-digit IDs, including leading zeroes.
    int sku, location, wave, original_group, assigned_group;
};
struct FixedVisit {
    int wave, location;
};
struct Data {
    std::vector<Location> locations;
    std::vector<Stock> stocks;
    std::vector<FixedVisit> fixed;
    size_t lines = 0;
};

static std::array<std::string_view, 11> fields_of(const std::string& raw) {
    std::string_view row(raw);
    if (!row.empty() && row.back() == '\r')
        row.remove_suffix(1);
    std::array<std::string_view, 11> fields;
    size_t start = 0;
    for (size_t i = 0; i < fields.size() - 1; ++i) {
        auto end = row.find('\t', start);
        require(end != std::string_view::npos, "Too few TSV fields");
        fields[i] = row.substr(start, end - start);
        start = end + 1;
    }
    fields.back() = row.substr(start);
    require(fields.back().find('\t') == std::string_view::npos, "Too many TSV fields");
    return fields;
}

static Data read_data(const fs::path& path, const Schedule& schedule) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "Cannot open source TSV");
    std::string line;
    std::getline(input, line);
    if (line.starts_with("\xEF\xBB\xBF"))
        line.erase(0, 3);
    auto headers = fields_of(line);
    const std::array<std::string_view, 11> official{
        "wellen_code",  "sku_code",           "national_line_type", "create_time",
        "inventory_id", "package_goods_type", "location_nm",        "sub_warehouse_id",
        "area_id",      "max_shelf_num",      "max_col_num"};
    require(headers == official, "Unexpected official F1 TSV header");
    Names zones, middles, cells, skus;
    std::unordered_map<CoordinateKey, int, CoordinateHash> positions;
    std::vector<CoordinateKey> keys;
    std::unordered_map<std::uint64_t, int> aisle_ends;
    const auto aisle_key = [](int zone, int aisle) {
        return static_cast<std::uint64_t>(zone) * 256 + aisle + 1;
    };
    Data data;
    data.stocks.reserve(3500000);
    data.fixed.reserve(2000000);
    std::vector<bool> found_wave(schedule.wave_group.size());
    while (std::getline(input, line)) {
        const auto fields = fields_of(line);
        auto found = schedule.waves.values.find(std::string(fields[0]));
        require(found != schedule.waves.values.end(), "Demand references an unassigned wave");
        int wave = found->second;
        found_wave[wave] = true;
        auto first_dash = fields[6].find('-');
        auto second_dash = fields[6].find('-', first_dash + 1);
        require(first_dash != std::string_view::npos && second_dash != std::string_view::npos,
                "Bad location segments");
        const auto middle = fields[6].substr(first_dash + 1, second_dash - first_dash - 1);
        int zone = zones.intern(std::string(fields[7]) + "\t" + std::string(fields[8]));
        CoordinateKey key{zone, middles.intern(middle), cells.intern(fields[6].substr(second_dash + 1))};
        auto [pos, inserted] = positions.try_emplace(key, static_cast<int>(keys.size()));
        if (inserted)
            keys.push_back(key);
        const int aisle = two_digits(middle);
        int& end = aisle_ends[aisle_key(zone, aisle)];
        end = std::max(end, parse_int(fields[9]));
        if (fields[5] == "1") {
            data.fixed.push_back({wave, pos->second});
        } else {
            require(fields[5] == "2", "Unknown pick type");
            require(!fields[4].empty() && fields[4].size() < 20, "Invalid inventory ID width");
            Stock stock;
            std::memcpy(stock.id.data(), fields[4].data(), fields[4].size());
            stock.sku = skus.intern(fields[1]);
            stock.location = pos->second;
            stock.wave = wave;
            stock.original_group = stock.assigned_group = schedule.wave_group[wave];
            data.stocks.push_back(stock);
        }
        ++data.lines;
    }
    require(std::all_of(found_wave.begin(), found_wave.end(), [](bool x) { return x; }),
            "Wave assignment contains unknown wave");
    const auto middle_names = middles.ordered_by_id();
    const auto cell_names = cells.ordered_by_id();
    std::vector<int> sorted(keys.size()), ranks(keys.size());
    std::iota(sorted.begin(), sorted.end(), 0);
    std::sort(sorted.begin(), sorted.end(), [&](int a, int b) {
        const auto& x = keys[a];
        const auto& y = keys[b];
        return std::tie(x.zone, middle_names[x.middle], cell_names[x.cell]) <
               std::tie(y.zone, middle_names[y.middle], cell_names[y.cell]);
    });
    data.locations.reserve(keys.size());
    for (int old : sorted) {
        ranks[old] = static_cast<int>(data.locations.size());
        auto key = keys[old];
        std::string_view middle = middle_names[key.middle], cell = cell_names[key.cell];
        const int aisle = two_digits(middle);
        const int shelf = middle.size() == 4 && aisle >= 0 ? two_digits(middle.substr(2, 2)) : -1;
        const int column = cell.size() == 2 && two_digits(cell) >= 0 ? cell[1] - '0' : -1;
        data.locations.push_back(
            {key.zone, aisle, shelf, column, aisle_ends.at(aisle_key(key.zone, aisle))});
    }
    for (auto& stock : data.stocks)
        stock.location = ranks[stock.location];
    for (auto& visit : data.fixed)
        visit.location = ranks[visit.location];
    return data;
}

// Optional business counterfactual. The source table stays untouched; augment
// the in-memory stock market key with the original subwarehouse, then run the
// same group plan, route score and assignment checks as in the unrestricted case.
static void restrict_to_original_subwarehouse(Data& data, const fs::path& path, const fs::path& report) {
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "Cannot read original subwarehouse IDs");
    std::string raw;
    std::getline(input, raw);
    auto columns = fields_of(raw);
    require(columns[4] == "inventory_id" && columns[5] == "package_goods_type" &&
            columns[7] == "sub_warehouse_id", "Incorrect subwarehouse source schema");
    Names warehouse;
    std::unordered_map<std::uint64_t, int> market_ids;
    std::vector<int> warehouse_of_zone;
    size_t row = 0;
    for (const auto& loc : data.locations)
        if (static_cast<size_t>(loc.zone) >= warehouse_of_zone.size()) warehouse_of_zone.resize(loc.zone + 1, -1);
    while (std::getline(input, raw)) {
        auto fields = fields_of(raw);
        if (fields[5] == "1") continue;
        require(row < data.stocks.size() && fields[5] == "2", "Subwarehouse source row count mismatch");
        auto& stock = data.stocks[row++];
        require(fields[4] == stock.id.data() && !fields[7].empty(),
                "Original inventory ID/subwarehouse did not match the cached stock");
        const int wh = warehouse.intern(fields[7]), z = data.locations[stock.location].zone;
        int& observed = warehouse_of_zone[z];
        if (observed == -1) observed = wh;
        require(observed == wh, "Source zone changed subwarehouse");
        const std::uint64_t key = (static_cast<std::uint64_t>(stock.sku) << 32) | static_cast<unsigned>(wh);
        auto [it, inserted] = market_ids.try_emplace(key, static_cast<int>(market_ids.size()));
        stock.sku = it->second;
    }
    require(row == data.stocks.size(), "Not every type-2 inventory row received its subwarehouse");
    std::ofstream out(report);
    out << "{\"market_key\":\"original SKU + original sub_warehouse_id + actual finish\","
        << "\"type2_inventory_rows_checked_by_literal_id\":" << row << ",\"subwarehouses\":"
        << warehouse.values.size() << ",\"distinct_sku_subwarehouse_keys\":" << market_ids.size() << "}\n";
}

static int distance(const Location& first, const Location& second) {
    if (first.shelf < 0 || second.shelf < 0)
        return 0;
    if (first.aisle != second.aisle)
        return 11 * std::abs(first.aisle - second.aisle) +
               3 * (first.aisle_end - first.shelf + second.aisle_end - second.shelf);
    if (first.shelf != second.shelf)
        return 3 * std::abs(first.shelf - second.shelf);
    if (first.column < 0 || second.column < 0)
        return 0;
    return 2 * std::abs(first.column - second.column);
}

struct Score {
    Integer seconds = 0;
    int tasks = 0;
};
static Score sorted_score(std::vector<FixedVisit>& visits, const std::vector<Location>& locations) {
    std::sort(visits.begin(), visits.end(), [](const FixedVisit& a, const FixedVisit& b) {
        return std::tie(a.wave, a.location) < std::tie(b.wave, b.location);
    });
    Score score;
    int previous_owner = -1, previous_location = -1, task_seconds = 0;
    for (auto [owner, loc] : visits) {
        if (owner != previous_owner || locations[previous_location].zone != locations[loc].zone) {
            if (previous_owner >= 0)
                require(task_seconds > 0, "Nonpositive route time");
            task_seconds = 60;
            score.seconds += 60;
            ++score.tasks;
        } else if (loc != previous_location) {
            const int edge = distance(locations[previous_location], locations[loc]);
            score.seconds += edge;
            task_seconds += edge;
        }
        previous_owner = owner;
        previous_location = loc;
    }
    if (!visits.empty())
        require(task_seconds > 0, "Nonpositive final route time");
    return score;
}

// This local cache stores the input geometry and inventory owners, never a
// candidate solution. run_inventory.py names the cache using the input SHA256.
// Wave IDs in the file are explicitly rebound to the new CSV by their text.
template <class T> static void write_binary(std::ostream& out, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    out.write(reinterpret_cast<const char*>(&value), sizeof(T));
}
template <class T> static void read_binary(std::istream& in, T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
}
static void save_input_cache(const fs::path& destination, const Data& data, const Schedule& plan,
                             Score fixed) {
    const auto stamp = Clock::now().time_since_epoch().count();
    auto partial = destination;
    partial += ".partial." + std::to_string(stamp);
    std::ofstream out(partial, std::ios::binary);
    require(out.good(), "Cannot create input cache");
    out.write("F1IC01LE", 8);
    std::array<std::uint64_t, 6> meta{data.lines,
                                      data.locations.size(),
                                      data.stocks.size(),
                                      plan.wave_group.size(),
                                      static_cast<std::uint64_t>(fixed.seconds),
                                      static_cast<std::uint64_t>(fixed.tasks)};
    write_binary(out, meta);
    for (const auto& name : plan.waves.ordered_by_id()) {
        require(name.size() < 1024, "Unreasonably long wave ID");
        write_binary(out, static_cast<std::uint32_t>(name.size()));
        out.write(name.data(), name.size());
    }
    static_assert(sizeof(Location) == 20 && sizeof(Stock) == 40);
    out.write(reinterpret_cast<const char*>(data.locations.data()),
              data.locations.size() * sizeof(Location));
    out.write(reinterpret_cast<const char*>(data.stocks.data()), data.stocks.size() * sizeof(Stock));
    out.close();
    require(!out.fail(), "Failed while writing input cache");
    std::error_code error;
    fs::rename(partial, destination, error);
    if (error && !fs::exists(destination))
        throw std::system_error(error);
    if (error)
        fs::remove(partial);
}

static Data load_input_cache(const fs::path& source, const Schedule& plan, Score& fixed) {
    std::ifstream in(source, std::ios::binary);
    std::array<char, 8> magic;
    read_binary(in, magic);
    require(std::string_view(magic.data(), magic.size()) == "F1IC01LE", "Unrecognized local input cache");
    std::array<std::uint64_t, 6> meta{};
    read_binary(in, meta);
    const auto file_size = fs::file_size(source);
    require(meta[1] <= file_size / sizeof(Location) && meta[2] <= file_size / sizeof(Stock) &&
                meta[3] == plan.wave_group.size(),
            "Invalid local cache sizes or changed wave universe");
    Data data;
    data.lines = meta[0];
    fixed = {static_cast<Integer>(meta[4]), static_cast<int>(meta[5])};
    std::vector<int> rebind(meta[3]);
    for (int& next : rebind) {
        std::uint32_t length = 0;
        read_binary(in, length);
        require(length < 1024, "Invalid cached wave name length");
        std::string name(length, '\0');
        in.read(name.data(), length);
        next = plan.waves.values.at(name);
    }
    data.locations.resize(meta[1]);
    data.stocks.resize(meta[2]);
    in.read(reinterpret_cast<char*>(data.locations.data()), data.locations.size() * sizeof(Location));
    in.read(reinterpret_cast<char*>(data.stocks.data()), data.stocks.size() * sizeof(Stock));
    require(in.good() && in.peek() == std::char_traits<char>::eof(), "Incomplete or oversized local cache");
    for (auto& stock : data.stocks) {
        require(stock.location >= 0 && static_cast<size_t>(stock.location) < data.locations.size() &&
                    stock.wave >= 0 && static_cast<size_t>(stock.wave) < rebind.size() &&
                    stock.id.back() == '\0',
                "Cached inventory index is invalid");
        stock.wave = rebind[stock.wave];
        stock.original_group = stock.assigned_group = plan.wave_group[stock.wave];
    }
    return data;
}

// Each level marks nonempty words in the level below. A predecessor/successor
// query visits at most log_64(number of locations) levels, even in a sparse zone.
class LocationSet {
  public:
    explicit LocationSet(size_t count) {
        do {
            count = (count + 63) / 64;
            words.emplace_back(count);
        } while (count > 1);
    }
    bool contains(int position) const { return (words.front()[position >> 6] >> (position & 63)) & 1; }
    void insert(int position) {
        for (auto& level : words) {
            auto& word = level[position >> 6];
            const bool already_nonempty = word != 0;
            word |= std::uint64_t{1} << (position & 63);
            if (already_nonempty)
                break;
            position >>= 6;
        }
    }
    void erase(int position) {
        for (auto& level : words) {
            auto& word = level[position >> 6];
            word &= ~(std::uint64_t{1} << (position & 63));
            if (word)
                break;
            position >>= 6;
        }
    }
    int previous(int position, unsigned level = 0) const {
        int word_index = position >> 6;
        auto bits = words[level][word_index] & ((std::uint64_t{1} << (position & 63)) - 1);
        if (!bits) {
            if (level + 1 == words.size())
                return NoLocation;
            word_index = previous(word_index, level + 1);
            if (word_index == NoLocation)
                return NoLocation;
            bits = words[level][word_index];
        }
        return word_index * 64 + 63 - std::countl_zero(bits);
    }
    int next(int position, unsigned level = 0) const {
        int word_index = position >> 6;
        const int bit = position & 63;
        auto bits = bit == 63 ? 0ULL : words[level][word_index] & (~std::uint64_t{0} << (bit + 1));
        if (!bits) {
            if (level + 1 == words.size())
                return NoLocation;
            word_index = next(word_index, level + 1);
            if (word_index == NoLocation)
                return NoLocation;
            bits = words[level][word_index];
        }
        return word_index * 64 + std::countr_zero(bits);
    }

  private:
    std::vector<std::vector<std::uint64_t>> words;
};

class Route {
  public:
    explicit Route(const std::vector<Location>& all) : locations(all), active(all.size()) {}
    int add_cost(int pos, int skip = NoLocation) const {
        if (active.contains(pos))
            return 0;
        int left = active.previous(pos);
        int right = active.next(pos);
        if (skip != NoLocation && left == skip)
            left = active.previous(skip);
        if (skip != NoLocation && right == skip)
            right = active.next(skip);
        return insertion(pos, left, right);
    }
    int replace_cost(int out, int in) const {
        if (out == in)
            return 0;
        if (extra.contains(out))
            return add_cost(in);
        int left = active.previous(out), right = active.next(out);
        return -insertion(out, left, right) + add_cost(in, out);
    }
    int left_boundary(int pos) const {
        const int left = active.previous(pos);
        return left != NoLocation && locations[left].zone == locations[pos].zone
                   ? left
                   : static_cast<int>(locations.size()) + locations[pos].zone;
    }
    bool contains(int pos) const { return active.contains(pos); }
    bool loses_visit(int pos) const { return !extra.contains(pos); }
    void put(int pos) {
        if (active.contains(pos)) {
            ++extra[pos];
            return;
        }
        seconds += add_cost(pos);
        active.insert(pos);
    }
    void take(int pos) {
        auto duplicate = extra.find(pos);
        if (duplicate != extra.end()) {
            if (--duplicate->second == 0)
                extra.erase(duplicate);
            return;
        }
        require(active.contains(pos), "Removing an absent location");
        seconds -= insertion(pos, active.previous(pos), active.next(pos));
        active.erase(pos);
    }
    Integer seconds = 0;

  private:
    const std::vector<Location>& locations;
    LocationSet active;
    std::unordered_map<int, int> extra;
    int insertion(int pos, int left, int right) const {
        const auto& point = locations[pos];
        bool same_left = left != NoLocation && locations[left].zone == point.zone;
        bool same_right = right != NoLocation && locations[right].zone == point.zone;
        if (!same_left && !same_right)
            return 60;
        if (!same_left)
            return distance(point, locations[right]);
        if (!same_right)
            return distance(locations[left], point);
        return distance(locations[left], point) + distance(point, locations[right]) -
               distance(locations[left], locations[right]);
    }
};

struct Block {
    int first, last;
};
struct Progress {
    Integer gain = 0;
    Integer moves = 0;
    Integer trials = 0;
};
struct Checkpoint {
    int pass;
    Integer type_2_seconds;
    Integer pair_gain;
    Integer transport_gain;
    Integer linked_gain;
    Integer cluster_gain;
    double seconds;
    Integer plateau_moves = 0;
};
struct InventoryBound {
    Integer seconds = 0, feasible_point_visits = 0, hit_intervals = 0, optimistic_transitions = 0;
    int mandatory_tasks = 0, long_predecessor_limit = 256, defensive_zone_floors = 0;
};
struct TidyResult {
    Integer seconds_before, seconds_after;
    size_t moved_before, moved_after;
    Integer pooled_restorations = 0, neutral_or_better_pairs = 0, reverted_sku_blocks = 0;
};

// Within a SKU-hour block of n units, a group with quota c must take one
// physical stock from every consecutive (n-c+1)-unit interval. If that
// whole interval is in one zone, its lexicographic travel path must hit
// that location interval. Relax capacity coupling between zones and groups,
// then find the cheapest ordered path that hits these necessary intervals.
struct HitInterval {
    int group, first, last;
};

static InventoryBound interval_lower_bound(const Data& data, const std::vector<int>& order,
                                           const std::vector<Block>& blocks, size_t groups) {
    InventoryBound result;
    std::vector<std::uint64_t> possible;
    std::vector<HitInterval> required;
    std::vector<bool> movable(data.stocks.size()), unsafe_zone;
    std::vector<int> places, destinations, count(groups);
    possible.reserve(data.stocks.size() * 2);
    required.reserve(data.stocks.size());
    const auto position = [](int g, int loc) {
        return (static_cast<std::uint64_t>(g) << 32) | static_cast<unsigned>(loc);
    };
    for (const auto& loc : data.locations) {
        if (static_cast<size_t>(loc.zone) >= unsafe_zone.size())
            unsafe_zone.resize(loc.zone + 1);
        if (loc.shelf >= 0 && loc.aisle_end < loc.shelf)
            unsafe_zone[loc.zone] = true;
    }
    for (Block block : blocks) {
        places.clear();
        destinations.clear();
        for (int i = block.first; i < block.last; ++i) {
            const int index = order[i];
            const auto& stock = data.stocks[index];
            movable[index] = true;
            places.push_back(stock.location);
            if (count[stock.original_group]++ == 0)
                destinations.push_back(stock.original_group);
        }
        std::sort(places.begin(), places.end());
        const int n = static_cast<int>(places.size());
        for (int g : destinations) {
            const int c = count[g];
            count[g] = 0;
            int last = NoLocation;
            for (int loc : places)
                if (loc != last) {
                    possible.push_back(position(g, loc));
                    last = loc;
                }
            for (int k = 0; k < c; ++k) {
                const int a = places[k], b = places[k + n - c];
                if (data.locations[a].zone == data.locations[b].zone)
                    required.push_back({g, a, b});
            }
        }
    }
    for (size_t i = 0; i < data.stocks.size(); ++i)
        if (!movable[i]) {
            const auto& stock = data.stocks[i];
            possible.push_back(position(stock.original_group, stock.location));
            required.push_back({stock.original_group, stock.location, stock.location});
        }
    std::sort(possible.begin(), possible.end());
    possible.erase(std::unique(possible.begin(), possible.end()), possible.end());
    std::sort(required.begin(), required.end(), [](const HitInterval& x, const HitInterval& y) {
        return std::tie(x.group, x.last, x.first) < std::tie(y.group, y.last, y.first);
    });
    required.erase(std::unique(required.begin(), required.end(),
                               [](const HitInterval& x, const HitInterval& y) {
                                   return x.group == y.group && x.first == y.first && x.last == y.last;
                               }),
                   required.end());
    result.feasible_point_visits = possible.size();
    result.hit_intervals = required.size();
    std::vector<int> points;
    std::vector<Integer> dp;
    std::deque<int> minima;
    size_t req_start = 0;
    for (size_t begin = 0; begin < possible.size();) {
        const int group = static_cast<int>(possible[begin] >> 32);
        const int z = data.locations[static_cast<unsigned>(possible[begin])].zone;
        size_t end = begin + 1;
        while (end < possible.size() && static_cast<int>(possible[end] >> 32) == group &&
               data.locations[static_cast<unsigned>(possible[end])].zone == z)
            ++end;
        size_t req_end = req_start;
        while (req_end < required.size() && required[req_end].group == group &&
               data.locations[required[req_end].last].zone == z)
            ++req_end;
        if (req_end != req_start) {
            ++result.mandatory_tasks;
            if (unsafe_zone[z]) {
                // The competition requires positive integer time for every task.
                // Use that conservative floor if any shelf end makes a negative arc possible.
                ++result.seconds;
                ++result.defensive_zone_floors;
            } else {
                points.clear();
                for (size_t i = begin; i < end; ++i)
                    points.push_back(static_cast<unsigned>(possible[i]));
                dp.resize(points.size());
                minima.clear();
                size_t requirement = req_start;
                int earliest = 0, largest_start = NoLocation;
                for (int j = 0; j < static_cast<int>(points.size()); ++j) {
                    while (requirement < req_end && required[requirement].last < points[j]) {
                        largest_start = std::max(largest_start, required[requirement].first);
                        ++requirement;
                    }
                    while (points[earliest] < largest_start)
                        ++earliest;
                    while (!minima.empty() && minima.front() < earliest)
                        minima.pop_front();
                    Integer best = 60;
                    if (largest_start != NoLocation) {
                        require(!minima.empty(), "No predecessor can hit the required interval");
                        if (j - earliest > result.long_predecessor_limit) {
                            // Every arc in this zone is nonnegative. Replacing these
                            // arc costs by zero can only lower the relaxation.
                            best = dp[minima.front()];
                            ++result.optimistic_transitions;
                        } else {
                            best = std::numeric_limits<Integer>::max();
                            for (int i = earliest; i < j; ++i)
                                best = std::min(best, dp[i] + distance(data.locations[points[i]],
                                                                       data.locations[points[j]]));
                        }
                    }
                    dp[j] = best;
                    while (!minima.empty() && dp[minima.back()] >= best)
                        minima.pop_back();
                    minima.push_back(j);
                }
                for (; requirement < req_end; ++requirement)
                    largest_start = std::max(largest_start, required[requirement].first);
                while (points[earliest] < largest_start)
                    ++earliest;
                const auto stop = std::min_element(dp.begin() + earliest, dp.end());
                require(stop != dp.end(), "Bound has no feasible endpoint");
                result.seconds += *stop;
            }
        }
        req_start = req_end;
        begin = end;
    }
    require(req_start == required.size(), "An obligatory interval lacked a possible task");
    return result;
}

static double elapsed(Clock::time_point from) {
    return std::chrono::duration<double>(Clock::now() - from).count();
}

template <class Iterator> static void shuffle_with_seed(Iterator begin, Iterator end, std::mt19937& rng) {
    // Fix the bounded-index rule as well as the generator for cross-library replay.
    for (auto length = end - begin; length > 1; --length) {
        const std::uint64_t chosen = (static_cast<std::uint64_t>(rng()) * length) >> 32;
        std::iter_swap(begin + length - 1, begin + chosen);
    }
}

class Allocation {
  public:
    Allocation(Data& data, const Schedule& schedule, unsigned seed)
        : data(data), schedule(schedule), rng(seed) {
        const int groups = static_cast<int>(schedule.groups.values.size());
        routes.reserve(groups);
        for (int g = 0; g < groups; ++g)
            routes.emplace_back(data.locations);
        for (const auto& item : data.stocks)
            routes[item.assigned_group].put(item.location);
        stock_order.resize(data.stocks.size());
        std::iota(stock_order.begin(), stock_order.end(), 0);
        std::sort(stock_order.begin(), stock_order.end(), [&](int a, int b) {
            const auto& x = data.stocks[a];
            const auto& y = data.stocks[b];
            const int hx = schedule.group_finish[x.original_group],
                      hy = schedule.group_finish[y.original_group];
            return std::tie(hx, x.sku, a) < std::tie(hy, y.sku, b);
        });
        for (int begin = 0; begin < static_cast<int>(stock_order.size());) {
            const auto& first = data.stocks[stock_order[begin]];
            const int finish = schedule.group_finish[first.original_group];
            bool eligible = false;
            int end = begin + 1;
            while (end < static_cast<int>(stock_order.size())) {
                const auto& stock = data.stocks[stock_order[end]];
                if (stock.sku != first.sku || schedule.group_finish[stock.original_group] != finish)
                    break;
                eligible |= stock.original_group != first.original_group;
                ++end;
            }
            if (eligible) {
                blocks.push_back({begin, end});
                movable_stocks += end - begin;
                largest_block = std::max(largest_block, end - begin);
            }
            begin = end;
        }
    }

    Integer route_total() const {
        Integer sum = 0;
        for (const auto& route : routes)
            sum += route.seconds;
        return sum;
    }
    Score independently_score() const {
        std::vector<FixedVisit> visits;
        visits.reserve(data.stocks.size());
        for (const auto& stock : data.stocks)
            visits.push_back({stock.assigned_group, stock.location});
        return sorted_score(visits, data.locations);
    }
    std::vector<Score> independently_score_periods() const {
        std::vector<std::vector<FixedVisit>> visits(schedule.finishes.values.size());
        for (const auto& stock : data.stocks)
            visits[schedule.group_finish[stock.assigned_group]].push_back(
                {stock.assigned_group, stock.location});
        std::vector<Score> totals;
        for (auto& segment : visits)
            totals.push_back(sorted_score(segment, data.locations));
        return totals;
    }

    // Secondary operational goal: undo unnecessary changes of inventory ID.
    // The primary walking cost may only decrease or remain identical.
    TidyResult reduce_edits(int passes) {
        const auto moved = [&]() {
            return static_cast<size_t>(
                std::count_if(data.stocks.begin(), data.stocks.end(),
                              [](const Stock& s) { return s.assigned_group != s.original_group; }));
        };
        TidyResult stats{route_total(), 0, moved(), 0};
        auto ordered_blocks = blocks;
        std::sort(ordered_blocks.begin(), ordered_blocks.end(),
                  [](Block a, Block b) { return a.first < b.first; });
        std::vector<int> rows, previous, chosen, groups, seats(routes.size());
        std::vector<bool> touched(routes.size());
        for (int iteration = 0; iteration < passes; ++iteration) {
            size_t before_count = moved();
            for (auto block : ordered_blocks) {
                rows.assign(stock_order.begin() + block.first, stock_order.begin() + block.last);
                std::sort(rows.begin(), rows.end(), [&](int a, int b) {
                    return std::tie(data.stocks[a].location, a) < std::tie(data.stocks[b].location, b);
                });
                for (int begin = 0; begin < static_cast<int>(rows.size());) {
                    int end = begin + 1;
                    while (end < static_cast<int>(rows.size()) &&
                           data.stocks[rows[end]].location == data.stocks[rows[begin]].location)
                        ++end;
                    if (end - begin > 1) {
                        const int n = end - begin;
                        previous.resize(n);
                        chosen.assign(n, -1);
                        int old_edits = 0;
                        for (int k = 0; k < n; ++k) {
                            const auto& s = data.stocks[rows[begin + k]];
                            previous[k] = s.assigned_group;
                            ++seats[s.assigned_group];
                            old_edits += s.assigned_group != s.original_group;
                        }
                        for (int k = 0; k < n; ++k) {
                            const auto& s = data.stocks[rows[begin + k]];
                            if (s.assigned_group == s.original_group) {
                                chosen[k] = s.original_group;
                                --seats[chosen[k]];
                            }
                        }
                        for (int k = 0; k < n; ++k) {
                            const auto& s = data.stocks[rows[begin + k]];
                            if (chosen[k] < 0 && seats[s.original_group] > 0) {
                                chosen[k] = s.original_group;
                                --seats[chosen[k]];
                            }
                        }
                        for (int k = 0; k < n; ++k)
                            if (chosen[k] < 0 && seats[previous[k]] > 0) {
                                chosen[k] = previous[k];
                                --seats[chosen[k]];
                            }
                        int left = 0;
                        for (int k = 0; k < n; ++k)
                            if (chosen[k] < 0) {
                                while (left < n && seats[previous[left]] == 0)
                                    ++left;
                                require(left < n, "Failed to conserve physical-location group counts");
                                chosen[k] = previous[left];
                                --seats[chosen[k]];
                            }
                        int edits = 0;
                        for (int k = 0; k < n; ++k)
                            edits += chosen[k] != data.stocks[rows[begin + k]].original_group;
                        require(edits <= old_edits,
                                "Identity restoration added changes at a fixed location");
                        if (edits < old_edits) {
                            for (int k = 0; k < n; ++k)
                                data.stocks[rows[begin + k]].assigned_group = chosen[k];
                            stats.pooled_restorations += old_edits - edits;
                        }
                    }
                    begin = end;
                }
                // Try first the exchanges that can send both inventories home.
                std::sort(rows.begin(), rows.end());
                for (int a : rows) {
                    auto& x = data.stocks[a];
                    if (x.assigned_group == x.original_group)
                        continue;
                    int choice = -1, identities = 0, best_time = 0;
                    for (int b : rows) {
                        const auto& y = data.stocks[b];
                        if (x.assigned_group == y.assigned_group || y.assigned_group == y.original_group)
                            continue;
                        int restored =
                            (x.original_group == y.assigned_group) + (y.original_group == x.assigned_group);
                        if (restored <= 0)
                            continue;
                        int delta = swap_cost(a, b);
                        if (delta < best_time || (delta == best_time && restored > identities)) {
                            choice = b;
                            identities = restored;
                            best_time = delta;
                        }
                    }
                    if (choice >= 0) {
                        require(exchange(a, choice) == best_time, "Ownership restoration delta mismatch");
                        ++stats.neutral_or_better_pairs;
                    }
                }
                previous.clear();
                groups.clear();
                for (int i : rows) {
                    const auto& s = data.stocks[i];
                    if (s.assigned_group == s.original_group)
                        continue;
                    previous.push_back(i);
                    for (int g : {s.assigned_group, s.original_group})
                        if (!touched[g]) {
                            touched[g] = true;
                            groups.push_back(g);
                        }
                }
                if (previous.empty())
                    continue;
                Integer prior = 0, candidate = 0;
                for (int g : groups)
                    prior += routes[g].seconds;
                for (int i : previous)
                    routes[data.stocks[i].assigned_group].take(data.stocks[i].location);
                for (int i : previous)
                    routes[data.stocks[i].original_group].put(data.stocks[i].location);
                for (int g : groups) {
                    candidate += routes[g].seconds;
                    touched[g] = false;
                }
                if (candidate <= prior) {
                    for (int i : previous)
                        data.stocks[i].assigned_group = data.stocks[i].original_group;
                    ++stats.reverted_sku_blocks;
                } else {
                    for (int i : previous)
                        routes[data.stocks[i].original_group].take(data.stocks[i].location);
                    for (int i : previous)
                        routes[data.stocks[i].assigned_group].put(data.stocks[i].location);
                }
            }
            if (moved() == before_count)
                break;
        }
        stats.seconds_after = route_total();
        stats.moved_after = moved();
        require(stats.seconds_after <= stats.seconds_before && stats.moved_after <= stats.moved_before,
                "Ownership cleanup worsened a primary or secondary metric");
        return stats;
    }
    void reshuffle() {
        shuffle_with_seed(blocks.begin(), blocks.end(), rng);
        for (Block block : blocks)
            shuffle_with_seed(stock_order.begin() + block.first, stock_order.begin() + block.last, rng);
    }
    Integer walk_equal_cost_face(int percent) {
        const Integer before = route_total();
        Integer accepted = 0;
        for (Block block : blocks) {
            if (static_cast<int>(rng() % 100) >= percent)
                continue;
            bool complete = false;
            const int limit = std::min(block.last, block.first + 8);
            for (int i = block.first; i < limit && !complete; ++i) {
                const int a = stock_order[i];
                const auto& x = data.stocks[a];
                for (int j = i + 1; j < limit; ++j) {
                    int b = stock_order[j];
                    const auto& y = data.stocks[b];
                    if (x.assigned_group == y.assigned_group || x.location == y.location)
                        continue;
                    const auto& first = routes[x.assigned_group];
                    const auto& second = routes[y.assigned_group];
                    bool changes_geometry = first.loses_visit(x.location) || !first.contains(y.location) ||
                                            second.loses_visit(y.location) || !second.contains(x.location);
                    if (changes_geometry && swap_cost(a, b) == 0) {
                        require(exchange(a, b) == 0, "A purported plateau exchange changed the route time");
                        ++accepted;
                        complete = true;
                        break;
                    }
                }
            }
        }
        require(before == route_total(), "Plateau walking changed the objective");
        return accepted;
    }

    Progress pair_sweep(int partners) {
        Progress result;
        for (Block block : blocks) {
            const int count = block.last - block.first;
            for (int p = block.first; p < block.last; ++p) {
                Stock& current = data.stocks[stock_order[p]];
                int best_partner = -1, best_delta = 0;
                const int candidates = std::min(count, partners);
                const int offset = count <= partners ? 0 : static_cast<int>(rng() % count);
                for (int k = 0; k < candidates; ++k) {
                    int q = block.first + ((offset + k) % count);
                    const Stock& candidate = data.stocks[stock_order[q]];
                    if (candidate.assigned_group == current.assigned_group ||
                        candidate.location == current.location)
                        continue;
                    int delta =
                        routes[current.assigned_group].replace_cost(current.location, candidate.location) +
                        routes[candidate.assigned_group].replace_cost(candidate.location, current.location);
                    if (delta < best_delta) {
                        best_delta = delta;
                        best_partner = q;
                    }
                }
                if (best_partner == -1)
                    continue;
                require(exchange(stock_order[p], stock_order[best_partner]) == best_delta,
                        "Pair delta mismatch");
                result.gain -= best_delta;
                ++result.moves;
            }
        }
        return result;
    }

    // Empty one SKU-time block, then rebuild its stock placement. Reserve scarce
    // destination seats for the stock points with the steepest alternative cost.
    // Compare with the exact previous total before committing the entire change.
    Progress transport_sweep(bool exact_small, bool linear_large) {
        Progress result;
        std::vector<int> seat_count(routes.size());
        std::vector<int> destinations, previous, next, priority, regret;
        for (Block block : blocks) {
            const int count = block.last - block.first;
            if (count < 3)
                continue;
            destinations.clear();
            previous.resize(count);
            next.resize(count);
            priority.resize(count);
            regret.resize(count);
            for (int k = 0; k < count; ++k) {
                const Stock& stock = data.stocks[stock_order[block.first + k]];
                const int group = previous[k] = stock.assigned_group;
                if (seat_count[group]++ == 0)
                    destinations.push_back(group);
            }
            Integer before = 0;
            for (int g : destinations)
                before += routes[g].seconds;
            for (int k = 0; k < count; ++k) {
                routes[previous[k]].take(data.stocks[stock_order[block.first + k]].location);
            }
            if (exact_small && count <= 9) {
                exact_small_block(block, destinations, seat_count, next);
                for (int k = 0; k < count; ++k) {
                    --seat_count[next[k]];
                    routes[next[k]].put(data.stocks[stock_order[block.first + k]].location);
                }
            } else if (linear_large && count <= 100) {
                linear_matching(block, destinations, seat_count, next);
                for (int k = 0; k < count; ++k) {
                    --seat_count[next[k]];
                    routes[next[k]].put(data.stocks[stock_order[block.first + k]].location);
                }
            } else {
                for (int k = 0; k < count; ++k) {
                    const int loc = data.stocks[stock_order[block.first + k]].location;
                    int best = std::numeric_limits<int>::max(), second = best;
                    for (int g : destinations) {
                        const int cost = routes[g].add_cost(loc);
                        if (cost < best) {
                            second = best;
                            best = cost;
                        } else if (cost < second)
                            second = cost;
                    }
                    regret[k] = second - best;
                    priority[k] = k;
                }
                std::stable_sort(priority.begin(), priority.end(),
                                 [&](int a, int b) { return regret[a] > regret[b]; });
                for (int k : priority) {
                    const int loc = data.stocks[stock_order[block.first + k]].location;
                    int best = std::numeric_limits<int>::max(), group = -1;
                    for (int g : destinations)
                        if (seat_count[g]) {
                            const int cost = routes[g].add_cost(loc);
                            if (cost < best || (cost == best && g == previous[k])) {
                                best = cost;
                                group = g;
                            }
                        }
                    require(group >= 0, "No feasible seat remains");
                    --seat_count[group];
                    next[k] = group;
                    routes[group].put(loc);
                }
            }
            Integer after = 0;
            for (int g : destinations)
                after += routes[g].seconds;
            if (after < before) {
                result.gain += before - after;
                ++result.moves;
                for (int k = 0; k < count; ++k)
                    data.stocks[stock_order[block.first + k]].assigned_group = next[k];
            } else {
                for (int k = 0; k < count; ++k)
                    routes[next[k]].take(data.stocks[stock_order[block.first + k]].location);
                for (int k = 0; k < count; ++k)
                    routes[previous[k]].put(data.stocks[stock_order[block.first + k]].location);
            }
        }
        return result;
    }

    // Edits in two different SKU blocks can change the same adjacent route edge.
    // Index their source/destination points by predecessor gap, then try the two
    // exchanges as one exact move, even when each single exchange is uphill.
    Progress linked_sweep() {
        struct Move {
            int a, b, block, delta;
        };
        struct Anchor {
            std::uint64_t key;
            int move;
        };
        std::vector<Move> moves;
        std::vector<Anchor> anchors;
        moves.reserve(movable_stocks);
        anchors.reserve(movable_stocks * 5);
        for (const Block block : blocks) {
            const int n = block.last - block.first;
            for (int k = 0; k < n; ++k) {
                const int a = stock_order[block.first + k];
                for (int l = k + 1; l < n && (n <= 12 || l <= k + 7); ++l) {
                    const int b = stock_order[block.first + l];
                    auto& x = data.stocks[a];
                    auto& y = data.stocks[b];
                    if (x.assigned_group == y.assigned_group || x.location == y.location)
                        continue;
                    int delta = swap_cost(a, b);
                    if (delta > 2200)
                        continue;
                    int id = static_cast<int>(moves.size());
                    moves.push_back({a, b, block.first, delta});
                    std::array<std::uint64_t, 8> edges;
                    int j = 0;
                    for (int group : {x.assigned_group, y.assigned_group}) {
                        for (int loc : {x.location, y.location}) {
                            auto group_key = static_cast<std::uint64_t>(group) << 32;
                            edges[j++] =
                                group_key | static_cast<unsigned>(routes[group].left_boundary(loc));
                            edges[j++] = group_key | static_cast<unsigned>(loc);
                        }
                    }
                    std::sort(edges.begin(), edges.end());
                    const auto stop = std::unique(edges.begin(), edges.end());
                    for (auto it = edges.begin(); it != stop; ++it)
                        anchors.push_back({*it, id});
                }
            }
        }
        std::sort(anchors.begin(), anchors.end(), [](const Anchor& a, const Anchor& b) {
            return std::tie(a.key, a.move) < std::tie(b.key, b.move);
        });
        std::vector<std::uint64_t> edges;
        const auto connect = [&](int a, int b) {
            if (a == b || moves[a].block == moves[b].block)
                return;
            if (a > b)
                std::swap(a, b);
            edges.push_back((static_cast<std::uint64_t>(a) << 32) | static_cast<unsigned>(b));
        };
        for (size_t i = 0; i < anchors.size();) {
            size_t end = i + 1;
            while (end < anchors.size() && anchors[end].key == anchors[i].key)
                ++end;
            if (end - i <= 32) {
                for (size_t a = i; a < end; ++a)
                    for (size_t b = a + 1; b < end; ++b)
                        connect(anchors[a].move, anchors[b].move);
            } else {
                std::vector<int> order;
                order.reserve(end - i);
                for (size_t j = i; j < end; ++j)
                    order.push_back(anchors[j].move);
                std::partial_sort(order.begin(), order.begin() + 6, order.end(), [&](int a, int b) {
                    return std::tie(moves[a].delta, a) < std::tie(moves[b].delta, b);
                });
                for (size_t j = i; j < end; ++j) {
                    for (size_t k = 0; k < 6; ++k)
                        connect(order[k], anchors[j].move);
                    for (size_t k = 1; k <= 6; ++k)
                        connect(anchors[j].move, anchors[i + (j - i + k) % (end - i)].move);
                }
            }
            i = end;
        }
        std::vector<Anchor>().swap(anchors);
        std::sort(edges.begin(), edges.end());
        edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
        Progress result;
        for (size_t begin = 0; begin < edges.size();) {
            const int first = static_cast<int>(edges[begin] >> 32);
            size_t end = begin + 1;
            while (end < edges.size() && static_cast<int>(edges[end] >> 32) == first)
                ++end;
            const auto a = moves[first];
            if (data.stocks[a.a].assigned_group == data.stocks[a.b].assigned_group) {
                begin = end;
                continue;
            }
            const int d1 = exchange(a.a, a.b);
            int best_total = std::min(0, d1), second = -1;
            for (size_t i = begin; i < end; ++i) {
                const auto id = static_cast<int>(static_cast<unsigned>(edges[i]));
                const auto b = moves[id];
                if (data.stocks[b.a].assigned_group == data.stocks[b.b].assigned_group)
                    continue;
                int combined = d1 + swap_cost(b.a, b.b);
                if (combined < best_total) {
                    best_total = combined;
                    second = id;
                }
            }
            if (second != -1) {
                const auto b = moves[second];
                require(d1 + exchange(b.a, b.b) == best_total, "Two-SKU delta mismatch");
            } else if (d1 >= 0) {
                require(d1 + exchange(a.a, a.b) == 0, "Two-SKU probe rollback failed");
            }
            if (best_total < 0) {
                result.gain -= best_total;
                ++result.moves;
            }
            begin = end;
        }
        return result;
    }

    // Select a disjoint set of legal swaps. Remove their stock temporarily:
    // remaining visits are fixed separators on each sorted path. Two binary
    // choices can interact only if they touch the same fixed-point gap.
    // Enumerate small connected components (and bounded neighborhoods of
    // larger ones) exactly using Gray-code updates of the genuine cost.
    Progress cluster_sweep(int maximum_individual_delta = -1) {
        struct Choice {
            int a, b;
        };
        struct Touch {
            std::uint64_t key;
            int location, choice;
        };
        std::vector<Choice> choices;
        choices.reserve(movable_stocks / 2);
        std::vector<unsigned char> matched;
        for (const auto block : blocks) {
            int n = block.last - block.first;
            matched.assign(n, 0);
            for (int k = 0; k < n; ++k)
                if (!matched[k]) {
                    const int a = stock_order[block.first + k];
                    int best = std::numeric_limits<int>::max(), partner = -1;
                    for (int j = k + 1; j < n; ++j)
                        if (!matched[j]) {
                            const int b = stock_order[block.first + j];
                            if (data.stocks[a].assigned_group == data.stocks[b].assigned_group ||
                                data.stocks[a].location == data.stocks[b].location)
                                continue;
                            int cost = swap_cost(a, b);
                            if (cost < best) {
                                best = cost;
                                partner = j;
                            }
                        }
                    if (partner >= 0 &&
                        (maximum_individual_delta < 0 || best <= maximum_individual_delta)) {
                        matched[k] = matched[partner] = 1;
                        choices.push_back({a, stock_order[block.first + partner]});
                    }
                }
        }
        const Integer before = route_total();
        for (auto choice : choices)
            for (int i : {choice.a, choice.b}) {
                const auto& stock = data.stocks[i];
                routes[stock.assigned_group].take(stock.location);
            }
        std::vector<Touch> touches;
        touches.reserve(4 * choices.size());
        std::vector<bool> effective(choices.size());
        for (int id = 0; id < static_cast<int>(choices.size()); ++id) {
            const auto& x = data.stocks[choices[id].a];
            const auto& y = data.stocks[choices[id].b];
            for (int g : {x.assigned_group, y.assigned_group})
                for (int loc : {x.location, y.location}) {
                    if (routes[g].contains(loc))
                        continue;
                    const auto key = (static_cast<std::uint64_t>(g) << 32) |
                                     static_cast<unsigned>(routes[g].left_boundary(loc));
                    effective[id] = true;
                    touches.push_back({key, loc, id});
                }
        }
        for (auto choice : choices)
            for (int i : {choice.a, choice.b}) {
                const auto& stock = data.stocks[i];
                routes[stock.assigned_group].put(stock.location);
            }
        require(route_total() == before, "Fixed-gap graph construction changed the inventory");
        std::sort(touches.begin(), touches.end(), [](const Touch& a, const Touch& b) {
            return std::tie(a.key, a.location, a.choice) < std::tie(b.key, b.location, b.choice);
        });
        std::vector<int> parent(choices.size());
        std::iota(parent.begin(), parent.end(), 0);
        auto root = [&](int a) {
            while (a != parent[a]) {
                parent[a] = parent[parent[a]];
                a = parent[a];
            }
            return a;
        };
        std::vector<std::vector<int>> adjacent(choices.size());
        for (size_t start = 0; start < touches.size();) {
            size_t end = start + 1;
            while (end < touches.size() && touches[end].key == touches[start].key)
                ++end;
            for (size_t i = start; i < end; ++i) {
                const int a = touches[i].choice;
                parent[root(a)] = root(touches[start].choice);
                for (size_t j = i + 1; j < end && j < i + 7; ++j) {
                    const int b = touches[j].choice;
                    if (a != b) {
                        adjacent[a].push_back(b);
                        adjacent[b].push_back(a);
                    }
                }
            }
            start = end;
        }
        std::vector<Touch>().swap(touches);
        std::vector<std::vector<int>> components(choices.size());
        for (int i = 0; i < static_cast<int>(choices.size()); ++i)
            if (effective[i])
                components[root(i)].push_back(i);
        Progress result;
        const auto enumerate = [&](const std::vector<int>& window) {
            const unsigned count = 1u << window.size();
            int delta = 0, best = 0;
            unsigned state = 0, selected = 0;
            for (unsigned step = 1; step < count; ++step) {
                int bit = std::countr_zero(step);
                const Choice& c = choices[window[bit]];
                delta += exchange(c.a, c.b);
                state ^= 1u << bit;
                if (delta < best) {
                    best = delta;
                    selected = state;
                }
            }
            unsigned restore = state ^ selected;
            while (restore) {
                int bit = std::countr_zero(restore);
                const Choice& c = choices[window[bit]];
                delta += exchange(c.a, c.b);
                restore &= restore - 1;
            }
            require(delta == best, "Binary neighborhood replay mismatch");
            result.gain -= best;
            result.moves += best < 0;
            result.trials += count;
        };
        std::vector<bool> used(choices.size());
        std::vector<int> window;
        for (auto& component : components)
            if (!component.empty()) {
                if (component.size() <= 12 && (component.size() <= 8 || result.trials < 3'000'000)) {
                    enumerate(component);
                    continue;
                }
                shuffle_with_seed(component.begin(), component.end(), rng);
                for (int seed : component)
                    if (!used[seed]) {
                        window.clear();
                        window.push_back(seed);
                        used[seed] = true;
                        for (size_t k = 0; k < window.size() && window.size() < 8; ++k) {
                            const auto& neighbors = adjacent[window[k]];
                            const size_t offset = neighbors.empty() ? 0 : rng() % neighbors.size();
                            for (size_t j = 0; j < neighbors.size() && window.size() < 8; ++j) {
                                const int v = neighbors[(offset + j) % neighbors.size()];
                                if (!used[v]) {
                                    used[v] = true;
                                    window.push_back(v);
                                }
                            }
                        }
                        enumerate(window);
                    }
            }
        require(before - route_total() == result.gain, "Binary neighborhoods did not reconcile");
        return result;
    }

    // For each SKU-hour, stock and demand counts match exactly in every group.
    // Keep every unchanged ownership, then pair remaining seats in stable input order.
    size_t write_mapping(const fs::path& path, bool short_cycles = false) const {
        std::vector<int> target(data.stocks.size(), -1);
        std::vector<std::vector<int>> demands(routes.size()), incoming(routes.size());
        std::vector<int> used;
        for (Block block : blocks) {
            used.clear();
            for (int k = block.first; k < block.last; ++k) {
                const int index = stock_order[k];
                const auto& stock = data.stocks[index];
                if (stock.original_group == stock.assigned_group)
                    continue;
                if (demands[stock.original_group].empty())
                    used.push_back(stock.original_group);
                demands[stock.original_group].push_back(index);
                incoming[stock.assigned_group].push_back(index);
            }
            for (int g : used) {
                auto& a = demands[g];
                auto& b = incoming[g];
                require(a.size() == b.size(), "SKU-group demand and stock counts differ");
                std::sort(a.begin(), a.end());
                std::sort(b.begin(), b.end());
                for (size_t i = 0; i < a.size(); ++i) {
                    const auto& from = data.stocks[a[i]];
                    const auto& to = data.stocks[b[i]];
                    require(from.sku == to.sku && schedule.group_finish[from.original_group] ==
                                                      schedule.group_finish[to.original_group],
                            "Cross-SKU or cross-hour assignment");
                    target[a[i]] = b[i];
                }
                a.clear();
                b.clear();
            }
        }
        if (short_cycles)
            simplify_closed_transfers(target, path.parent_path() / "cycle_structure.json");
        std::vector<unsigned char> taken(data.stocks.size());
        std::ofstream stream(path, std::ios::binary);
        require(stream.good(), "Cannot write inventory mapping");
        stream << "inventory_id\tinventory_id_new\n";
        size_t moved = 0;
        for (size_t i = 0; i < target.size(); ++i) {
            int j = target[i] < 0 ? static_cast<int>(i) : target[i];
            require(!taken[j]++, "A stock record was assigned multiple times");
            require(data.stocks[j].assigned_group == data.stocks[i].original_group &&
                        data.stocks[j].sku == data.stocks[i].sku &&
                        schedule.group_finish[data.stocks[j].original_group] ==
                            schedule.group_finish[data.stocks[i].original_group],
                    "Written inventory record does not serve its actual request group, SKU and finish");
            if (j == static_cast<int>(i))
                continue;
            stream << data.stocks[i].id.data() << '\t' << data.stocks[j].id.data() << '\n';
            ++moved;
        }
        stream.close();
        require(!stream.fail(), "Inventory mapping write failed");
        return moved;
    }

    size_t block_count() const { return blocks.size(); }
    InventoryBound stock_lower_bound() const {
        return interval_lower_bound(data, stock_order, blocks, routes.size());
    }
    size_t movable_stocks = 0;
    int largest_block = 0;

  private:
    static std::map<int, int> cycle_histogram(const std::vector<int>& target) {
        std::map<int, int> histogram;
        std::vector<unsigned char> visited(target.size());
        for (int i = 0; i < static_cast<int>(target.size()); ++i) {
            if (visited[i] || target[i] < 0 || target[i] == i)
                continue;
            int j = i, length = 0;
            while (!visited[j]) {
                visited[j] = 1;
                ++length;
                j = target[j];
                require(j >= 0 && j < static_cast<int>(target.size()), "A written transfer is not closed");
            }
            require(j == i && length >= 2, "A written transfer does not form a nontrivial cycle");
            ++histogram[length];
        }
        return histogram;
    }
    void simplify_closed_transfers(std::vector<int>& target, const fs::path& output) const {
        struct Arc {
            int row, from, to;
        };
        const auto before = cycle_histogram(target);
        std::vector<Arc> edges;
        Integer max_pairs = 0;
        int unavoidable_max_length = before.empty() ? 0 : 2;
        const auto moved_before = std::count_if(target.begin(), target.end(), [](int x) { return x >= 0; });
        for (Block block : blocks) {
            edges.clear();
            for (int k = block.first; k < block.last; ++k) {
                const int i = stock_order[k];
                const auto& stock = data.stocks[i];
                if (stock.original_group != stock.assigned_group)
                    edges.push_back({i, stock.original_group, stock.assigned_group});
            }
            if (edges.empty())
                continue;
            std::sort(edges.begin(), edges.end(), [](const Arc& a, const Arc& b) { return a.row < b.row; });
            std::map<std::pair<int, int>, int> multiplicity;
            for (auto e : edges)
                ++multiplicity[{e.from, e.to}];
            for (const auto& [direction, count] : multiplicity)
                if (direction.first < direction.second) {
                    const auto reverse = multiplicity.find({direction.second, direction.first});
                    if (reverse != multiplicity.end())
                        max_pairs += std::min(count, reverse->second);
                }
            std::vector<unsigned char> remaining(edges.size(), 1);
            int leftovers = static_cast<int>(edges.size());
            // Direct pairs consume no resources needed by another unordered group pair.
            for (int i = 0; i < static_cast<int>(edges.size()); ++i)
                if (remaining[i]) {
                    for (int j = i + 1; j < static_cast<int>(edges.size()); ++j) {
                        if (remaining[j] && edges[i].from == edges[j].to && edges[i].to == edges[j].from) {
                            target[edges[i].row] = edges[j].row;
                            target[edges[j].row] = edges[i].row;
                            remaining[i] = remaining[j] = 0;
                            leftovers -= 2;
                            break;
                        }
                    }
                }
            // For a residual edge u->v, its own cycle needs a return from v to
            // u. The shortest residual return distance gives a necessary bound
            // that is independent of how we decompose the remaining transfers.
            std::vector<unsigned char> visited_source(routes.size());
            for (size_t i = 0; i < edges.size(); ++i)
                if (remaining[i] && !visited_source[edges[i].to]) {
                    const int start = edges[i].to;
                    visited_source[start] = 1;
                    std::vector<int> hops(routes.size(), -1), pending{start};
                    hops[start] = 0;
                    for (size_t h = 0; h < pending.size(); ++h) {
                        const int u = pending[h];
                        for (size_t j = 0; j < edges.size(); ++j) {
                            const auto edge = edges[j];
                            if (remaining[j] && edge.from == u && hops[edge.to] < 0) {
                                hops[edge.to] = hops[u] + 1;
                                pending.push_back(edge.to);
                            }
                        }
                    }
                    for (size_t j = 0; j < edges.size(); ++j)
                        if (remaining[j] && edges[j].to == start) {
                            require(hops[edges[j].from] >= 1,
                                    "Residual transfer has no directed return path");
                            unavoidable_max_length =
                                std::max(unavoidable_max_length, 1 + hops[edges[j].from]);
                        }
                }
            // The residual directed multigraph is balanced. Remove a shortest
            // directed cycle at each step. Every incoming inventory still goes
            // to exactly the same group as in the computed route.
            while (leftovers) {
                std::vector<int> best;
                for (int first = 0; first < static_cast<int>(edges.size()); ++first)
                    if (remaining[first]) {
                        const int source = edges[first].to, goal = edges[first].from;
                        std::vector<int> parent_edge(routes.size(), -1), pending{source};
                        parent_edge[source] = -2;
                        for (size_t h = 0; h < pending.size() && parent_edge[goal] == -1; ++h) {
                            int u = pending[h];
                            for (int j = 0; j < static_cast<int>(edges.size()); ++j) {
                                auto e = edges[j];
                                if (remaining[j] && e.from == u && parent_edge[e.to] == -1) {
                                    pending.push_back(e.to);
                                    parent_edge[e.to] = j;
                                }
                            }
                        }
                        if (parent_edge[goal] < 0)
                            continue;
                        std::vector<int> path;
                        for (int u = goal; u != source; u = edges[parent_edge[u]].from)
                            path.push_back(parent_edge[u]);
                        std::reverse(path.begin(), path.end());
                        path.insert(path.begin(), first);
                        if (best.empty() || path.size() < best.size())
                            best = std::move(path);
                        if (best.size() == 3)
                            break;
                    }
                require(!best.empty(), "Balanced SKU-hour transfers did not decompose into cycles");
                for (size_t k = 0; k < best.size(); ++k) {
                    int e = best[k], predecessor = best[(k + best.size() - 1) % best.size()];
                    require(edges[predecessor].to == edges[e].from,
                            "Cycle assigned a stock to the wrong group");
                    target[edges[e].row] = edges[predecessor].row;
                    remaining[e] = 0;
                }
                leftovers -= static_cast<int>(best.size());
            }
        }
        auto after = cycle_histogram(target);
        const int observed_maximum = after.empty() ? 0 : after.rbegin()->first;
        require(observed_maximum >= unavoidable_max_length,
                "Residual shortest-cycle bound exceeded the witness");
        const auto pairs = after.find(2);
        require((pairs == after.end() ? 0 : pairs->second) == max_pairs,
                "Direct two-way exchanges did not attain the exact group-flow upper bound");
        require(moved_before == std::count_if(target.begin(), target.end(), [](int x) { return x >= 0; }),
                "Cycle reconstruction changed the number of reassigned records");
        std::ofstream json(output);
        const auto write_histogram = [&](const std::map<int, int>& distribution) {
            json << '{';
            bool comma = false;
            for (auto [length, count] : distribution) {
                if (comma)
                    json << ',';
                comma = true;
                json << '"' << length << "\":" << count;
            }
            json << '}';
        };
        json << "{\"moved_rows\": " << moved_before << ", \"maximum_reciprocal_pairs\": " << max_pairs
             << ", \"max_cycle_length_lower_bound_at_max_pairs\": " << unavoidable_max_length
             << ", \"observed_max_cycle_length\": " << observed_maximum
             << ", \"minimum_possible_max_cycle_length_certified\": "
             << (observed_maximum == unavoidable_max_length ? "true" : "false")
             << ", \"every_physical_stock_keeps_its_group\": true, \"before\": ";
        write_histogram(before);
        json << ", \"after\": ";
        write_histogram(after);
        json << "}\n";
    }

    int swap_cost(int a, int b) const {
        const auto& x = data.stocks[a];
        const auto& y = data.stocks[b];
        return routes[x.assigned_group].replace_cost(x.location, y.location) +
               routes[y.assigned_group].replace_cost(y.location, x.location);
    }
    int exchange(int a, int b) {
        auto& x = data.stocks[a];
        auto& y = data.stocks[b];
        Route& first = routes[x.assigned_group];
        Route& second = routes[y.assigned_group];
        const Integer before = first.seconds + second.seconds;
        first.take(x.location);
        second.take(y.location);
        first.put(y.location);
        second.put(x.location);
        std::swap(x.assigned_group, y.assigned_group);
        return static_cast<int>(first.seconds + second.seconds - before);
    }
    void exact_small_block(Block block, const std::vector<int>& destinations, const std::vector<int>& seats,
                           std::vector<int>& picked) {
        const int n = block.last - block.first, full = (1 << n) - 1;
        constexpr int inf = std::numeric_limits<int>::max() / 4;
        std::vector<int> dp(full + 1, inf), next_dp(full + 1);
        std::vector<std::vector<int>> trace(destinations.size(), std::vector<int>(full + 1, -1));
        dp[0] = 0;
        for (size_t d = 0; d < destinations.size(); ++d) {
            const int g = destinations[d], cap = seats[g];
            std::vector<std::pair<int, int>> choices;
            const Integer before = routes[g].seconds;
            for (int mask = 1; mask <= full; ++mask) {
                if (std::popcount(static_cast<unsigned>(mask)) != cap)
                    continue;
                if (cap == 1) {
                    int k = std::countr_zero(static_cast<unsigned>(mask));
                    choices.emplace_back(
                        mask, routes[g].add_cost(data.stocks[stock_order[block.first + k]].location));
                } else {
                    for (int k = 0; k < n; ++k)
                        if (mask & (1 << k))
                            routes[g].put(data.stocks[stock_order[block.first + k]].location);
                    choices.emplace_back(mask, static_cast<int>(routes[g].seconds - before));
                    for (int k = n - 1; k >= 0; --k)
                        if (mask & (1 << k))
                            routes[g].take(data.stocks[stock_order[block.first + k]].location);
                }
            }
            std::fill(next_dp.begin(), next_dp.end(), inf);
            for (int mask = 0; mask <= full; ++mask)
                if (dp[mask] != inf) {
                    for (auto [subset, cost] : choices)
                        if (!(mask & subset)) {
                            const int combined = mask | subset;
                            if (dp[mask] + cost < next_dp[combined]) {
                                next_dp[combined] = dp[mask] + cost;
                                trace[d][combined] = subset;
                            }
                        }
                }
            dp.swap(next_dp);
        }
        int remaining = full;
        for (int d = static_cast<int>(destinations.size()) - 1; d >= 0; --d) {
            const int subset = trace[d][remaining];
            require(subset > 0, "Exact SKU partition is infeasible");
            for (int k = 0; k < n; ++k)
                if (subset & (1 << k))
                    picked[k] = destinations[d];
            remaining ^= subset;
        }
    }

    // A minimum-cost matching is exact for singleton group quotas. Repeated seats
    // approximate nonlinear insertion costs; the caller always checks their true cost.
    void linear_matching(Block block, const std::vector<int>& destinations,
                         const std::vector<int>& capacities, std::vector<int>& picked) {
        const int n = block.last - block.first;
        std::vector<int> seats(1, -1);
        for (int g : destinations)
            seats.insert(seats.end(), capacities[g], g);
        std::vector<std::vector<int>> cost(n + 1, std::vector<int>(n + 1));
        for (int i = 1; i <= n; ++i) {
            int loc = data.stocks[stock_order[block.first + i - 1]].location;
            for (int j = 1; j <= n; ++j)
                cost[i][j] = routes[seats[j]].add_cost(loc);
        }
        std::vector<int> u(n + 1), v(n + 1), owner(n + 1), previous(n + 1);
        for (int i = 1; i <= n; ++i) {
            owner[0] = i;
            std::vector<int> best(n + 1, std::numeric_limits<int>::max());
            std::vector<bool> seen(n + 1);
            int j = 0;
            do {
                seen[j] = true;
                int row = owner[j], next = 0, delta = std::numeric_limits<int>::max();
                for (int k = 1; k <= n; ++k)
                    if (!seen[k]) {
                        int x = cost[row][k] - u[row] - v[k];
                        if (x < best[k]) {
                            best[k] = x;
                            previous[k] = j;
                        }
                        if (best[k] < delta) {
                            delta = best[k];
                            next = k;
                        }
                    }
                for (int k = 0; k <= n; ++k) {
                    if (seen[k]) {
                        u[owner[k]] += delta;
                        v[k] -= delta;
                    } else
                        best[k] -= delta;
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
            picked[owner[j] - 1] = seats[j];
    }
    Data& data;
    const Schedule& schedule;
    std::mt19937 rng;
    std::vector<Route> routes;
    std::vector<int> stock_order;
    std::vector<Block> blocks;
};

static void resume_mapping(Data& data, const Schedule& schedule, const fs::path& path) {
    std::unordered_map<std::string_view, int> by_id;
    by_id.reserve(data.stocks.size());
    for (int i = 0; i < static_cast<int>(data.stocks.size()); ++i) {
        require(by_id.try_emplace(data.stocks[i].id.data(), i).second, "Duplicate source inventory id");
    }
    std::vector<unsigned char> source(data.stocks.size()), destination(data.stocks.size());
    std::ifstream input(path, std::ios::binary);
    require(input.good(), "Cannot open warm-start swap file");
    std::string line;
    std::getline(input, line);
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    require(line == "inventory_id\tinventory_id_new", "Unexpected swap table columns");
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::string_view row(line);
        const size_t tab = row.find('\t');
        require(tab != std::string_view::npos, "Invalid swap row");
        const int a = by_id.at(row.substr(0, tab)), b = by_id.at(row.substr(tab + 1));
        auto& from = data.stocks[a];
        auto& to = data.stocks[b];
        require(!source[a]++ && !destination[b]++, "Duplicate warm-start source or destination");
        require(from.sku == to.sku &&
                    schedule.group_finish[from.original_group] == schedule.group_finish[to.original_group],
                "Warm-start mapping violates the SKU or finish-hour constraint");
        to.assigned_group = from.original_group;
    }
    require(source == destination, "The sparse warm-start table is not a closed permutation");
}

static void save_report(const fs::path& path, const Data& data, const Schedule& schedule,
                        const Allocation& allocation, Score fixed, Score variable, Integer start_cost,
                        size_t moved, const std::vector<Checkpoint>& progress,
                        const InventoryBound& bound) {
    std::ofstream json(path);
    require(json.good(), "Cannot write results");
    json << "{\n  \"rows\": " << data.lines << ", \"groups\": " << schedule.groups.values.size()
         << ", \"finish_hours\": " << schedule.finishes.values.size()
         << ", \"unique_route_locations\": " << data.locations.size()
         << ",\n  \"type_2_rows\": " << data.stocks.size()
         << ", \"eligible_sku_hours\": " << allocation.block_count()
         << ", \"eligible_rows\": " << allocation.movable_stocks
         << ", \"largest_sku_hour\": " << allocation.largest_block
         << ",\n  \"type_1_seconds\": " << fixed.seconds << ", \"type_1_tasks\": " << fixed.tasks
         << ",\n  \"start_type_2_seconds\": " << start_cost << ", \"type_2_seconds\": " << variable.seconds
         << ", \"type_2_tasks\": " << variable.tasks
         << ",\n  \"total_seconds\": " << fixed.seconds + variable.seconds << ", \"moved_rows\": " << moved
         << ", \"verified_full_rescore\": true,\n  \"fixed_schedule_inventory_lower_bound\": {"
         << "\"type_2_seconds\": " << bound.seconds
         << ", \"total_seconds\": " << fixed.seconds + bound.seconds
         << ", \"possible_group_locations\": " << bound.feasible_point_visits
         << ", \"mandatory_intervals\": " << bound.hit_intervals
         << ", \"forced_group_zone_tasks\": " << bound.mandatory_tasks
         << ", \"optimistic_zero_cost_transitions\": " << bound.optimistic_transitions
         << ", \"predecessor_limit\": " << bound.long_predecessor_limit
         << ", \"defensive_floor_tasks\": " << bound.defensive_zone_floors << "},\n  \"passes\": [\n";
    for (size_t i = 0; i < progress.size(); ++i) {
        const auto& s = progress[i];
        json << "    {\"pass\": " << s.pass << ", \"type_2_seconds\": " << s.type_2_seconds
             << ", \"pair_gain\": " << s.pair_gain << ", \"transport_gain\": " << s.transport_gain
             << ", \"linked_gain\": " << s.linked_gain << ", \"cluster_gain\": " << s.cluster_gain
             << ", \"equal_cost_exchanges\": " << s.plateau_moves << ", \"runtime_seconds\": " << s.seconds
             << "}" << (i + 1 == progress.size() ? "" : ",") << '\n';
    }
    json << "  ]\n}\n";
}

static std::vector<Checkpoint> improve(Allocation& allocation, int passes, int partners, bool advanced,
                                       Integer fixed, bool restricted_neighborhoods = false,
                                       int plateau = 0) {
    std::vector<Checkpoint> checkpoints;
    for (int pass = 1; pass <= passes; ++pass) {
        const auto start = Clock::now();
        const Integer before = allocation.route_total();
        allocation.reshuffle();
        const Integer neutral =
            plateau > 0 && pass >= 8 && pass % 5 == 3 ? allocation.walk_equal_cost_face(plateau) : 0;
        Progress transport;
        if (pass % 2 == 0)
            transport = allocation.transport_sweep(advanced, advanced && pass % 4 == 2);
        auto pair = allocation.pair_sweep(partners);
        Progress linked;
        if (advanced && pass % 4 == 0)
            linked = allocation.linked_sweep();
        Progress cluster;
        if (advanced && pass % 6 == 0)
            cluster = allocation.cluster_sweep();
        if (restricted_neighborhoods && pass % 3 == 0) {
            constexpr int limits[] = {0, 6, 20, 60, 150, 3, 12, 36};
            const auto extra = allocation.cluster_sweep(limits[(pass / 3 - 1) % 8]);
            cluster.gain += extra.gain;
            cluster.moves += extra.moves;
            cluster.trials += extra.trials;
        }
        const Integer cost = allocation.route_total();
        require(before - cost == pair.gain + transport.gain + linked.gain + cluster.gain,
                "Incremental total did not reconcile");
        checkpoints.push_back(
            {pass, cost, pair.gain, transport.gain, linked.gain, cluster.gain, elapsed(start), neutral});
        std::cerr << "pass " << pass << ": total=" << fixed + cost << " pair_gain=" << pair.gain
                  << " transport_gain=" << transport.gain << " pair_swaps=" << pair.moves
                  << " reallocated_blocks=" << transport.moves << " linked_gain=" << linked.gain
                  << " linked_moves=" << linked.moves << " cluster_gain=" << cluster.gain
                  << " binary_configs=" << cluster.trials << " neutral_moves=" << neutral << " in "
                  << elapsed(start) << "s\n";
    }
    return checkpoints;
}

static std::vector<int> comma_seeds(const std::string& text) {
    std::vector<int> result;
    size_t begin = 0;
    while (begin < text.size()) {
        size_t comma = text.find(',', begin);
        int value = parse_int(
            std::string_view(text).substr(begin, comma == std::string::npos ? comma : comma - begin));
        require(value >= 0, "A per-period seed is negative");
        result.push_back(value);
        if (comma == std::string::npos)
            break;
        begin = comma + 1;
    }
    return result;
}

static std::vector<Checkpoint>
solve_independent_periods(Data& data, const Schedule& plan, int passes, int partners, int base_seed,
                          const std::vector<int>& custom_seeds, const std::vector<int>& custom_passes,
                          bool restricted, int plateau, const std::vector<int>& local_plateaus,
                          Integer& initial, const fs::path& output) {
    const auto finish_names = plan.finishes.ordered_by_id();
    const auto wave_names = plan.waves.ordered_by_id();
    require(custom_seeds.empty() || custom_seeds.size() == finish_names.size(),
            "Provide one seed per finish in chronological order");
    require(custom_passes.empty() || custom_passes.size() == finish_names.size(),
            "Provide one pass budget per finish");
    require(local_plateaus.empty() || local_plateaus.size() == finish_names.size(),
            "Provide one plateau sampling rate per finish");
    std::vector<int> chronological(finish_names.size());
    std::iota(chronological.begin(), chronological.end(), 0);
    std::sort(chronological.begin(), chronological.end(),
              [&](int x, int y) { return finish_names[x] < finish_names[y]; });
    std::vector<std::string> smallest_wave(plan.groups.values.size());
    for (int w = 0; w < static_cast<int>(wave_names.size()); ++w) {
        auto& name = smallest_wave[plan.wave_group[w]];
        if (name.empty() || wave_names[w] < name)
            name = wave_names[w];
    }
    std::vector<std::vector<int>> rows_by_finish(finish_names.size());
    for (int i = 0; i < static_cast<int>(data.stocks.size()); ++i)
        rows_by_finish[plan.group_finish[data.stocks[i].original_group]].push_back(i);
    std::vector<Checkpoint> combined(passes);
    std::ofstream report(output / "periods.json");
    report
        << "{\n  \"canonical_groups\": \"lexicographic minimum wave name in each group\", \"periods\": [\n";
    for (size_t ordinal = 0; ordinal < chronological.size(); ++ordinal) {
        const int finish = chronological[ordinal];
        const int seed = custom_seeds.empty() ? base_seed : custom_seeds[ordinal];
        const int local_passes = custom_passes.empty() ? passes : custom_passes[ordinal];
        const int local_plateau = local_plateaus.empty() ? plateau : local_plateaus[ordinal];
        require(local_plateau >= 0 && local_plateau <= 100, "Per-period plateau rate must be in 0..100");
        require(local_passes >= 0 && local_passes <= passes,
                "Per-period pass budget is outside the overall budget");
        std::vector<int> local_to_global;
        for (int g = 0; g < static_cast<int>(plan.group_finish.size()); ++g)
            if (plan.group_finish[g] == finish)
                local_to_global.push_back(g);
        std::sort(local_to_global.begin(), local_to_global.end(),
                  [&](int a, int b) { return smallest_wave[a] < smallest_wave[b]; });
        Schedule local_plan;
        local_plan.finishes.intern(finish_names[finish]);
        std::vector<int> global_to_local(plan.group_finish.size(), -1);
        for (int g : local_to_global) {
            global_to_local[g] = local_plan.groups.intern(smallest_wave[g]);
            local_plan.group_finish.push_back(0);
        }
        Data part;
        part.locations.swap(data.locations);
        const auto& rows = rows_by_finish[finish];
        part.stocks.reserve(rows.size());
        for (int index : rows) {
            Stock stock = data.stocks[index];
            stock.original_group = global_to_local[stock.original_group];
            stock.assigned_group = global_to_local[stock.assigned_group];
            require(stock.original_group >= 0 && stock.assigned_group >= 0,
                    "A stock crossed a finish boundary");
            part.stocks.push_back(stock);
        }
        {
            Allocation local(part, local_plan, seed);
            Integer start = local.route_total();
            initial += start;
            std::cerr << "finish=" << finish_names[finish] << " seed=" << seed
                      << " groups=" << local_to_global.size() << " start_type2=" << start << "\n";
            auto per_pass = improve(local, local_passes, partners, true, 0, restricted, local_plateau);
            const Score exact = local.independently_score();
            require(exact.seconds == local.route_total(), "Per-period full route rescore disagreed");
            report << "    {\"finish\": " << std::quoted(finish_names[finish]) << ", \"seed\": " << seed
                   << ", \"passes\": " << local_passes << ", \"plateau_percent\": " << local_plateau
                   << ", \"groups\": " << local_to_global.size() << ", \"rows\": " << rows.size()
                   << ", \"start_type_2_seconds\": " << start << ", \"type_2_seconds\": " << exact.seconds
                   << ", \"type_2_tasks\": " << exact.tasks << "}"
                   << (ordinal + 1 == chronological.size() ? "" : ",") << '\n';
            for (int i = 0; i < passes; ++i) {
                combined[i].pass = i + 1;
                if (i >= local_passes) {
                    combined[i].type_2_seconds += exact.seconds;
                    continue;
                }
                combined[i].type_2_seconds += per_pass[i].type_2_seconds;
                combined[i].pair_gain += per_pass[i].pair_gain;
                combined[i].transport_gain += per_pass[i].transport_gain;
                combined[i].linked_gain += per_pass[i].linked_gain;
                combined[i].cluster_gain += per_pass[i].cluster_gain;
                combined[i].seconds += per_pass[i].seconds;
                combined[i].plateau_moves += per_pass[i].plateau_moves;
            }
        }
        for (size_t k = 0; k < rows.size(); ++k)
            data.stocks[rows[k]].assigned_group = local_to_global[part.stocks[k].assigned_group];
        part.locations.swap(data.locations);
    }
    report << "  ]\n}\n";
    return combined;
}

static int run(const std::vector<std::string>& supplied) {
    std::vector<std::string> args = supplied;
    int tidy_passes = 0, plateau = 0;
    bool short_cycles = false, same_warehouse = false;
    std::vector<int> per_finish_plateau;
    while (args.size() > 1 && (args.back().starts_with("tidy=") || args.back().starts_with("plateau=") ||
                               args.back().starts_with("plateaus=") || args.back() == "short-cycles" ||
                               args.back() == "same-warehouse")) {
        if (args.back().starts_with("tidy="))
            tidy_passes = parse_int(std::string_view(args.back()).substr(5));
        else if (args.back().starts_with("plateau="))
            plateau = parse_int(std::string_view(args.back()).substr(8));
        else if (args.back().starts_with("plateaus="))
            per_finish_plateau = comma_seeds(args.back().substr(9));
        else if (args.back() == "short-cycles")
            short_cycles = true;
        else
            same_warehouse = true;
        args.pop_back();
    }
    if (args.size() < 10 || args.size() > 12) {
        std::cerr << "usage: inventory_swap SOURCE_TSV WAVE_CSV OUTPUT_DIR PASSES PARTNER_LIMIT SEED "
                     "WARM_TSV_OR_DASH CACHE_PATH_OR_DASH basic|advanced|periodic|periodic-deep "
                     "[SEEDS_CSV_OR_DASH [PERIOD_PASSES_CSV]]\n";
        return 2;
    }
    auto overall_start = Clock::now();
    const fs::path source = fs::u8path(args[1]), waves = fs::u8path(args[2]), output = fs::u8path(args[3]);
    const int passes = parse_int(args[4]), partners = parse_int(args[5]), seed = parse_int(args[6]);
    const bool advanced = args[9] == "advanced", restricted = args[9] == "periodic-deep";
    const bool periodic = args[9] == "periodic" || restricted;
    require(per_finish_plateau.empty() || periodic, "Per-period plateau rates require periodic mode");
    require(advanced || periodic || args[9] == "basic", "Unknown optimization mode");
    require(args.size() == 10 || periodic, "Per-period seeds require periodic mode");
    require(passes >= 0 && partners >= 2 && seed >= 0, "Invalid pass, partner, or seed setting");
    require(tidy_passes >= 0, "Negative ID restoration pass budget");
    require(plateau >= 0 && plateau <= 100, "Plateau sampling percentage must be between 0 and 100");
    fs::create_directories(output);
    const auto plan = read_schedule(waves);
    Data data;
    Score fixed;
    const fs::path cache = fs::u8path(args[8]);
    if (args[8] != "-" && fs::is_regular_file(cache)) {
        data = load_input_cache(cache, plan, fixed);
    } else {
        data = read_data(source, plan);
        fixed = sorted_score(data.fixed, data.locations);
        std::vector<FixedVisit>().swap(data.fixed);
        if (args[8] != "-")
            save_input_cache(cache, data, plan, fixed);
    }
    std::cerr << "loaded " << data.lines << " rows; " << data.locations.size() << " route locations in "
              << elapsed(overall_start) << "s\n";
    if (same_warehouse)
        restrict_to_original_subwarehouse(data, source, output / "warehouse_scope.json");
    if (args[7] != "-")
        resume_mapping(data, plan, fs::u8path(args[7]));
    Integer initial = 0;
    std::vector<Checkpoint> checkpoints;
    std::unique_ptr<Allocation> allocation;
    if (periodic) {
        auto seeds = args.size() >= 11 && args[10] != "-" ? comma_seeds(args[10]) : std::vector<int>{};
        auto budgets = args.size() == 12 ? comma_seeds(args[11]) : std::vector<int>{};
        checkpoints = solve_independent_periods(data, plan, passes, partners, seed, seeds, budgets,
                                                restricted, plateau, per_finish_plateau, initial, output);
        allocation = std::make_unique<Allocation>(data, plan, static_cast<unsigned>(seed));
    } else {
        allocation = std::make_unique<Allocation>(data, plan, static_cast<unsigned>(seed));
        initial = allocation->route_total();
        std::cerr << "start fixed=" << fixed.seconds << " variable=" << initial
                  << " eligible_rows=" << allocation->movable_stocks
                  << " sku_hours=" << allocation->block_count() << " largest=" << allocation->largest_block
                  << " elapsed=" << elapsed(overall_start) << "s\n";
        checkpoints = improve(*allocation, passes, partners, advanced, fixed.seconds, false, plateau);
    }
    if (tidy_passes) {
        const auto tidy = allocation->reduce_edits(tidy_passes);
        auto latest = allocation->independently_score_periods();
        auto clocks = plan.finishes.ordered_by_id();
        std::ofstream report(output / "ownership.json");
        report << "{\n  \"type2_seconds_before\": " << tidy.seconds_before
               << ", \"type2_seconds_after\": " << tidy.seconds_after
               << ", \"moved_before\": " << tidy.moved_before << ", \"moved_after\": " << tidy.moved_after
               << ", \"same_location_restorations\": " << tidy.pooled_restorations
               << ", \"neutral_or_better_pair_exchanges\": " << tidy.neutral_or_better_pairs
               << ", \"reverted_sku_hours\": " << tidy.reverted_sku_blocks << ", \"periods\": [";
        for (size_t i = 0; i < latest.size(); ++i) {
            if (i)
                report << ',';
            report << "{\"finish\":" << std::quoted(clocks[i])
                   << ",\"type_2_seconds\":" << latest[i].seconds << ",\"type_2_tasks\":" << latest[i].tasks
                   << "}";
        }
        report << "]\n}\n";
    }
    const Score variable = allocation->independently_score();
    require(variable.seconds == allocation->route_total(), "Final independent sorted rescore disagreed");
    auto bound = allocation->stock_lower_bound();
    require(bound.seconds <= variable.seconds,
            "Fixed-wave lower bound exceeds a verified feasible solution");
    const size_t moved = allocation->write_mapping(output / "inventory_moves.tsv", short_cycles);
    save_report(output / "optimizer_result.json", data, plan, *allocation, fixed, variable, initial, moved,
                checkpoints, bound);
    std::cerr << "verified total=" << fixed.seconds + variable.seconds << " moved=" << moved
              << " fixed-schedule lower bound=" << fixed.seconds + bound.seconds
              << " elapsed=" << elapsed(overall_start) << "s\n";
    return 0;
}

#if !defined(SHEIN_INVENTORY_EMBEDDED)
#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    std::vector<std::string> args;
    for (int i = 0; i < argc; ++i) {
        const auto utf8 = fs::path(argv[i]).u8string();
        args.emplace_back(reinterpret_cast<const char*>(utf8.data()), utf8.size());
    }
#else
int main(int argc, char** argv) {
    std::vector<std::string> args(argv, argv + argc);
#endif
    try {
        return run(args);
    } catch (const std::exception& ex) {
        std::cerr << "inventory optimization failed: " << ex.what() << "\n";
        return 1;
    }
}
#endif
