// SHEIN F1: materialize the official TSVs and audit the serialized result.
// The verifier reads original inventory IDs and locations as byte strings.
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using Text = std::string_view;
using Index = std::uint32_t;
using Seconds = std::int64_t;
constexpr Index MISSING = std::numeric_limits<Index>::max();
constexpr auto SOURCE_HEADER = "wellen_code\tsku_code\tnational_line_type\tcreate_time\tinventory_id\tpackage_goods_type\tlocation_nm\tsub_warehouse_id\tarea_id\tmax_shelf_num\tmax_col_num";
constexpr auto EXTRA_HEADER = "wellen_group_code\tlocation_nm_new\tinventory_id_new\twellen_group_finish_time";
constexpr auto TIME_HEADER = "date_hour\twellen_group_code\tpackage_goods_type\twellen_code\tarea_id\ttimecost";

[[noreturn]] static void fail(const std::string& message) {
    throw std::runtime_error(message);
}

static void require(bool condition, const std::string& message) {
    if (!condition) fail(message);
}

class MappedSource {
    const char* bytes_{};
    std::size_t length_{};
public:
    explicit MappedSource(const fs::path& path) {
        length_ = static_cast<std::size_t>(fs::file_size(path));
        require(length_ > 0, "Empty source TSV");
#ifdef _WIN32
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file != INVALID_HANDLE_VALUE, "Cannot open source TSV");
        HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        CloseHandle(file);
        require(mapping != nullptr, "Cannot map source TSV");
        bytes_ = static_cast<const char*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
        CloseHandle(mapping);
        require(bytes_ != nullptr, "Cannot view source TSV mapping");
#else
        int file = ::open(path.c_str(), O_RDONLY);
        require(file >= 0, "Cannot open source TSV");
        void* region = mmap(nullptr, length_, PROT_READ, MAP_PRIVATE, file, 0);
        ::close(file);
        require(region != MAP_FAILED, "Cannot map source TSV");
        bytes_ = static_cast<const char*>(region);
#endif
    }
    MappedSource(const MappedSource&) = delete;
    MappedSource& operator=(const MappedSource&) = delete;
    ~MappedSource() {
#ifdef _WIN32
        if (bytes_) UnmapViewOfFile(bytes_);
#else
        if (bytes_) munmap(const_cast<char*>(bytes_), length_);
#endif
    }
    Text view() const { return {bytes_, length_}; }
};

static Text strip_bom(Text line) {
    if (line.starts_with("\xef\xbb\xbf")) line.remove_prefix(3);
    return line;
}

static bool next_line(Text& remaining, Text& line) {
    if (remaining.empty()) return false;
    const auto found = remaining.find('\n');
    if (found == Text::npos) {
        line = remaining;
        remaining = {};
    } else {
        line = remaining.substr(0, found);
        remaining.remove_prefix(found + 1);
    }
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    return true;
}

static bool next_line(std::istream& stream, std::string& line) {
    if (!std::getline(stream, line)) {
        require(stream.eof() && !stream.bad(), "Input read failed");
        return false;
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
}

static std::ifstream open_input(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    require(file.is_open(), "Cannot open an input file");
    return file;
}

static std::ofstream open_output(const fs::path& path) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    require(file.is_open(), "Cannot open an output file");
    file.exceptions(std::ios::badbit | std::ios::failbit);
    return file;
}

template <std::size_t N>
static std::array<Text, N> fields(Text line) {
    std::array<Text, N> result;
    for (std::size_t i = 0; i + 1 < N; ++i) {
        const auto pos = line.find('\t');
        if (pos == Text::npos) fail("TSV row has too few columns");
        result[i] = line.substr(0, pos);
        line.remove_prefix(pos + 1);
    }
    if (line.find('\t') != Text::npos) fail("TSV row has extra columns");
    result.back() = line;
    return result;
}

static void header(std::istream& file, Text expected) {
    std::string line;
    require(next_line(file, line) && strip_bom(line) == expected, "Unexpected input header");
}

static int decimal(Text value) {
    int result = 0;
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), result);
    if (value.empty() || error != std::errc{} || end != value.data() + value.size() || result < 0)
        fail("Invalid nonnegative integer");
    return result;
}

static bool digit(char ch) { return ch >= '0' && ch <= '9'; }
static bool all_digits(Text value) {
    return !value.empty() && std::all_of(value.begin(), value.end(), digit);
}

struct Timestamp {
    Seconds second;
    int nanosecond;
};

static Timestamp timestamp(Text value, bool exact_hour) {
    if (value.size() < 19 || value[4] != '-' || value[7] != '-' || value[10] != ' ' ||
        value[13] != ':' || value[16] != ':') fail("Invalid timestamp format");
    auto number = [&](int start, int count) {
        const auto portion = value.substr(start, count);
        if (!all_digits(portion)) fail("Timestamp components must contain ASCII digits");
        return decimal(portion);
    };
    const std::chrono::year_month_day day{
        std::chrono::year{number(0, 4)}, std::chrono::month{unsigned(number(5, 2))},
        std::chrono::day{unsigned(number(8, 2))}};
    const int hour = number(11, 2), minute = number(14, 2), second = number(17, 2);
    if (!day.ok() || hour > 23 || minute > 59 || second > 59) fail("Invalid date or time");
    if (exact_hour && (value.size() != 19 || minute || second)) fail("Group finish is not an exact hour");
    int fraction = 0;
    if (value.size() > 19) {
        require(value[19] == '.' && all_digits(value.substr(20)), "Invalid timestamp fraction");
        std::size_t i = 20;
        for (; i < 29; ++i) fraction = 10 * fraction + (i < value.size() ? value[i] - '0' : 0);
        for (; i < value.size(); ++i) require(value[i] == '0', "Unsupported subnanosecond precision");
    }
    return {std::chrono::sys_days{day}.time_since_epoch().count() * 86400 + hour * 3600 + minute * 60 + second,
            fraction};
}

static std::string format_hour(Seconds value) {
    using namespace std::chrono;
    const sys_seconds moment{seconds{value}};
    const auto day = floor<days>(moment);
    const year_month_day ymd{day};
    std::ostringstream out;
    out << std::setfill('0') << std::setw(4) << int(ymd.year()) << '-' << std::setw(2)
        << unsigned(ymd.month()) << '-' << std::setw(2) << unsigned(ymd.day()) << ' '
        << std::setw(2) << duration_cast<hours>(moment - day).count() << ":00:00";
    return out.str();
}

struct Wave {
    Text name, line, created_text;
    Timestamp created;
    std::uint64_t pieces = 0;
};
struct Zone {
    Text warehouse, area;
    std::array<int, 100> aisle_end{};
};
struct Item {
    Text id, sku, location;
    Index wave, zone, middle, cell;
    std::uint8_t type;
};
struct Middle {
    int aisle, shelf;
};
struct IdEntry {
    std::size_t hash;
    Index row;
};

class Symbols {
    std::unordered_map<Text, Index> lookup_;
    std::vector<Text> values_;
public:
    Index add(Text symbol) {
        const auto [it, added] = lookup_.try_emplace(symbol, static_cast<Index>(values_.size()));
        if (added) values_.push_back(symbol);
        return it->second;
    }
    std::pair<std::vector<Text>, std::vector<Index>> ranks() const {
        auto ordered = values_;
        std::sort(ordered.begin(), ordered.end());
        std::vector<Index> rank(values_.size());
        for (Index i = 0; i < ordered.size(); ++i) rank[lookup_.at(ordered[i])] = i;
        return {ordered, rank};
    }
};

class Stock {
    const MappedSource mapped_;
    std::vector<IdEntry> ids_;
public:
    std::vector<Item> items;
    std::vector<Wave> waves;
    std::vector<Zone> zones;
    std::vector<Middle> middles;
    std::vector<int> columns;
    std::unordered_map<Text, Index> wave_index, zone_index;
    explicit Stock(const fs::path& source) : mapped_(source) {
        Text input = mapped_.view(), line;
        require(next_line(input, line) && strip_bom(line) == SOURCE_HEADER, "Unexpected original F1 header");
        const auto total = std::count(input.begin(), input.end(), '\n') + (!input.empty() && input.back() != '\n');
        require(total > 0 && static_cast<std::uint64_t>(total) < MISSING, "Unsupported source row count");
        items.reserve(total);
        ids_.reserve(total);
        Symbols shelf_codes, cell_codes;
        while (next_line(input, line)) {
            const auto f = fields<11>(line);
            if (f[0].empty() || f[1].empty() || f[2].empty() || f[4].empty() || f[6].empty() ||
                f[7].empty() || f[8].empty()) fail("Original row is missing a required field");
            require(f[5] == "1" || f[5] == "2", "Invalid original pick type");
            const bool group_pick = f[5] == "2";
            const auto [wave, fresh_wave] = wave_index.try_emplace(f[0], static_cast<Index>(waves.size()));
            if (fresh_wave) waves.push_back({f[0], f[2], f[3], timestamp(f[3], false)});
            auto& wave_data = waves[wave->second];
            if (wave_data.line != f[2] || wave_data.created_text != f[3]) fail("Wave source metadata conflict");
            wave_data.pieces += group_pick;
            const auto [zone, fresh_zone] = zone_index.try_emplace(f[8], static_cast<Index>(zones.size()));
            if (fresh_zone) {
                zones.push_back({f[7], f[8]});
                zones.back().aisle_end.fill(-1);
            }
            auto& zone_data = zones[zone->second];
            if (zone_data.warehouse != f[7]) fail("A source area appears in two warehouses");
            const auto first = f[6].find('-');
            const auto second = first == Text::npos ? Text::npos : f[6].find('-', first + 1);
            if (first == Text::npos || second == Text::npos) fail("Invalid three-part source location");
            const auto middle = f[6].substr(first + 1, second - first - 1);
            const auto cell = f[6].substr(second + 1);
            if (middle.size() >= 2 && all_digits(middle.substr(0, 2)) && !f[9].empty()) {
                const int aisle = decimal(middle.substr(0, 2));
                zone_data.aisle_end[aisle] = std::max(zone_data.aisle_end[aisle], decimal(f[9]));
            }
            ids_.push_back({std::hash<Text>{}(f[4]), static_cast<Index>(items.size())});
            items.push_back({f[4], f[1], f[6], wave->second, zone->second, shelf_codes.add(middle),
                             cell_codes.add(cell), static_cast<std::uint8_t>(group_pick ? 2 : 1)});
        }
        const auto [sorted_shelves, shelf_rank] = shelf_codes.ranks();
        const auto [sorted_cells, cell_rank] = cell_codes.ranks();
        for (const auto text : sorted_shelves) {
            const bool good = text.size() == 4 && all_digits(text);
            middles.push_back({good ? decimal(text.substr(0, 2)) : -1, good ? decimal(text.substr(2, 2)) : -1});
        }
        for (const auto text : sorted_cells)
            columns.push_back(text.size() == 2 && all_digits(text) ? text[1] - '0' : -1);
        for (auto& item : items) {
            item.middle = shelf_rank[item.middle];
            item.cell = cell_rank[item.cell];
        }
        std::sort(ids_.begin(), ids_.end(), [](const auto& a, const auto& b) { return a.hash < b.hash; });
        for (std::size_t i = 0; i < ids_.size();) {
            std::size_t j = i + 1;
            while (j < ids_.size() && ids_[j].hash == ids_[i].hash) ++j;
            for (std::size_t x = i; x < j; ++x)
                for (std::size_t y = i; y < x; ++y)
                    if (items[ids_[x].row].id == items[ids_[y].row].id) fail("Duplicate original inventory ID");
            i = j;
        }
    }
    Text source_data() const {
        Text data = mapped_.view(), ignored;
        next_line(data, ignored);
        return data;
    }
    Index find_inventory(Text id) const {
        const auto hash = std::hash<Text>{}(id);
        auto it = std::lower_bound(ids_.begin(), ids_.end(), hash,
                                   [](const IdEntry& entry, std::size_t h) { return entry.hash < h; });
        for (; it != ids_.end() && it->hash == hash; ++it)
            if (items[it->row].id == id) return it->row;
        fail("Output references an inventory ID absent from the input");
    }
};

struct Group {
    std::string name, finish_text;
    Seconds finish;
};
struct Schedule {
    std::map<std::string, Index, std::less<>> by_name;
    std::vector<Group> groups;
    std::vector<Index> of_wave;
    explicit Schedule(std::size_t waves) : of_wave(waves, MISSING) {}
    void bind(Index wave, Text group, Text finish) {
        if (of_wave[wave] != MISSING) {
            const auto& prior = groups[of_wave[wave]];
            if (prior.name != group || prior.finish_text != finish) fail("Inconsistent group or finish for a wave");
            return;
        }
        if (group.empty() || group.find_first_of("\r\n\t") != Text::npos) fail("Invalid group identifier");
        auto it = by_name.find(group);
        if (it == by_name.end()) {
            const auto parsed = timestamp(finish, true);
            const auto i = static_cast<Index>(groups.size());
            groups.push_back({std::string(group), std::string(finish), parsed.second});
            it = by_name.emplace(groups.back().name, i).first;
        } else if (groups[it->second].finish_text != finish) {
            fail("Conflicting finish times within one group");
        }
        of_wave[wave] = it->second;
    }
};

static Schedule read_schedule(const Stock& stock, const fs::path& file) {
    auto stream = open_input(file);
    header(stream, "wellen_code\tgroup\tgroup_finish_time");
    std::string row;
    Schedule schedule(stock.waves.size());
    while (next_line(stream, row)) {
        auto f = fields<3>(row);
        auto wave = stock.wave_index.find(f[0]);
        require(wave != stock.wave_index.end(), "Unknown wave in assignment");
        require(schedule.of_wave[wave->second] == MISSING, "Duplicate wave in assignment");
        schedule.bind(wave->second, f[1], f[2]);
    }
    return schedule;
}

static std::vector<Index> read_swaps(const Stock& stock, const fs::path& file) {
    std::vector<Index> targets(stock.items.size());
    std::iota(targets.begin(), targets.end(), Index{0});
    if (file == fs::path("-")) return targets;
    auto stream = open_input(file);
    header(stream, "inventory_id\tinventory_id_new");
    std::vector<unsigned char> seen(targets.size());
    std::string row;
    while (next_line(stream, row)) {
        const auto f = fields<2>(row);
        Index from = stock.find_inventory(f[0]), to = stock.find_inventory(f[1]);
        if (seen[from]++) fail("Duplicate source inventory ID in the sparse mapping");
        targets[from] = to;
    }
    return targets;
}

struct Stats {
    std::size_t max_waves = 0, max_pieces = 0, max_lines = 0;
    Seconds max_wait_ns = 0;
    std::size_t moved = 0, moved_group = 0, moved_area = 0, moved_warehouse = 0;
    std::uint64_t total = 0, fixed_seconds = 0;
    std::size_t tasks = 0, fixed_tasks = 0;
    std::uint64_t min_task = std::numeric_limits<std::uint64_t>::max(), max_task = 0;
};

static void validate_plan(const Stock& stock, const Schedule& schedule, const std::vector<Index>& targets,
                          Stats& stats) {
    struct Counts {
        std::size_t waves = 0, pieces = 0;
        std::set<Text> lines;
    };
    std::vector<Counts> counts(schedule.groups.size());
    for (Index w = 0; w < stock.waves.size(); ++w) {
        const auto group = schedule.of_wave[w];
        if (group == MISSING) fail("A wave was not assigned");
        const auto& wave = stock.waves[w];
        auto& group_counts = counts[group];
        ++group_counts.waves;
        group_counts.pieces += wave.pieces;
        group_counts.lines.insert(wave.line);
        const Seconds seconds = schedule.groups[group].finish - wave.created.second;
        if (seconds < 0 || seconds > 43201) fail("Wave waiting time outside its time window");
        const Seconds wait = seconds * 1000000000 - wave.created.nanosecond;
        if (wait < 0 || wait > 43200LL * 1000000000) fail("Wave waiting time outside [0,12h]");
        stats.max_wait_ns = std::max(stats.max_wait_ns, wait);
    }
    for (const auto& count : counts) {
        if (count.waves < 1 || count.waves > 24 || count.pieces < 1 || count.pieces > 85000 ||
            count.lines.size() > 7) fail("Wave count, group pieces, or group country-line count violates limits");
        stats.max_waves = std::max(stats.max_waves, count.waves);
        stats.max_pieces = std::max(stats.max_pieces, count.pieces);
        stats.max_lines = std::max(stats.max_lines, count.lines.size());
    }
    std::vector<unsigned char> used(targets.size());
    for (Index i = 0; i < targets.size(); ++i) {
        const Index j = targets[i];
        if (j >= targets.size() || used[j]++) fail("Inventory not assigned one-to-one");
        if (i == j) continue;
        const auto& demand = stock.items[i];
        const auto& donor = stock.items[j];
        if (demand.type != 2 || donor.type != 2) fail("A type-1 inventory or demand was swapped");
        if (demand.sku != donor.sku) fail("Inventory substituted across SKUs");
        const auto group = schedule.of_wave[demand.wave], other = schedule.of_wave[donor.wave];
        if (schedule.groups[group].finish != schedule.groups[other].finish)
            fail("Inventory swap spans group completion hours");
        ++stats.moved;
        stats.moved_group += group != other;
        stats.moved_area += demand.zone != donor.zone;
        stats.moved_warehouse += stock.zones[demand.zone].warehouse != stock.zones[donor.zone].warehouse;
    }
}

struct Visit { Index owner, zone, middle, cell; };
struct Task { Index owner, zone; Seconds cost; };
static std::uint64_t task_key(Index owner, Index zone) {
    return (std::uint64_t(owner) << 32) | zone;
}

static Seconds movement(const Stock& stock, const Visit& a, const Visit& b) {
    const auto old = stock.middles[a.middle], next = stock.middles[b.middle];
    if (old.shelf < 0 || next.shelf < 0) return 0;
    if (old.aisle != next.aisle) {
        const auto& ends = stock.zones[b.zone].aisle_end;
        if (ends[old.aisle] < 0 || ends[next.aisle] < 0) fail("Missing aisle end on a cross-aisle move");
        return 11LL * std::abs(next.aisle - old.aisle) + 3LL * (ends[old.aisle] - old.shelf)
               + 3LL * (ends[next.aisle] - next.shelf);
    }
    if (old.shelf != next.shelf) return 3LL * std::abs(next.shelf - old.shelf);
    const int c1 = stock.columns[a.cell], c2 = stock.columns[b.cell];
    return c1 < 0 || c2 < 0 ? 0 : 2LL * std::abs(c2 - c1);
}

static std::vector<Task> compute_tasks(const Stock& stock, const Schedule& schedule,
                                       const std::vector<Index>& targets, Stats& stats) {
    std::vector<Visit> visits;
    visits.reserve(targets.size());
    const Index nw = static_cast<Index>(stock.waves.size());
    for (Index i = 0; i < targets.size(); ++i) {
        const auto& demand = stock.items[i];
        const auto& target = stock.items[targets[i]];
        const Index owner = demand.type == 1 ? demand.wave : nw + schedule.of_wave[demand.wave];
        visits.push_back({owner, target.zone, target.middle, target.cell});
    }
    std::sort(visits.begin(), visits.end(), [](const Visit& a, const Visit& b) {
        return std::tie(a.owner, a.zone, a.middle, a.cell) < std::tie(b.owner, b.zone, b.middle, b.cell);
    });
    std::vector<Task> tasks;
    for (std::size_t i = 0; i < visits.size();) {
        const auto& first = visits[i];
        std::size_t j = i + 1;
        Seconds cost = 60;
        while (j < visits.size() && visits[j].owner == first.owner && visits[j].zone == first.zone) {
            cost += movement(stock, visits[j - 1], visits[j]);
            ++j;
        }
        if (cost <= 0) fail("Nonpositive task cost");
        tasks.push_back({first.owner, first.zone, cost});
        stats.total += cost;
        if (first.owner < nw) {
            stats.fixed_seconds += cost;
            ++stats.fixed_tasks;
        }
        stats.min_task = std::min(stats.min_task, static_cast<std::uint64_t>(cost));
        stats.max_task = std::max(stats.max_task, static_cast<std::uint64_t>(cost));
        i = j;
    }
    stats.tasks = tasks.size();
    return tasks;
}

static void write_group_file(const Stock& stock, const Schedule& schedule, const std::vector<Index>& targets,
                             const fs::path& path) {
    auto file = open_output(path);
    file << SOURCE_HEADER << '\t' << EXTRA_HEADER << '\n';
    Text data = stock.source_data(), original;
    for (Index i = 0; i < targets.size(); ++i) {
        if (!next_line(data, original)) fail("Original row missing at export");
        const auto& group = schedule.groups[schedule.of_wave[stock.items[i].wave]];
        const auto& target = stock.items[targets[i]];
        file << original << '\t' << group.name << '\t' << target.location << '\t' << target.id << '\t'
             << group.finish_text << '\n';
    }
    require(data.empty(), "Unexpected extra original rows");
    file.close();
}

static void write_time_file(const Stock& stock, const Schedule& schedule, const std::vector<Task>& tasks,
                            const fs::path& path) {
    auto file = open_output(path);
    file << TIME_HEADER << '\n';
    const Index nw = static_cast<Index>(stock.waves.size());
    for (const auto& task : tasks) {
        const bool by_wave = task.owner < nw;
        const auto& group = schedule.groups[by_wave ? schedule.of_wave[task.owner] : task.owner - nw];
        file << group.finish_text << '\t' << group.name << '\t' << (by_wave ? "1" : "2") << '\t'
             << (by_wave ? stock.waves[task.owner].name : Text{}) << '\t' << stock.zones[task.zone].area << '\t'
             << task.cost << '\n';
    }
    file.close();
}

static std::pair<Schedule, std::vector<Index>> read_group_file(const Stock& stock, const fs::path& file) {
    auto stream = open_input(file);
    header(stream, std::string(SOURCE_HEADER) + "\t" + EXTRA_HEADER);
    Schedule schedule(stock.waves.size());
    std::vector<Index> targets(stock.items.size());
    Text data = stock.source_data(), original;
    std::string buffer;
    for (Index i = 0; i < targets.size(); ++i) {
        if (!next_line(stream, buffer) || !next_line(data, original)) fail("A result row is missing");
        const Text row(buffer);
        if (row.size() <= original.size() || row[original.size()] != '\t' || !row.starts_with(original))
            fail("Original 11 columns differ byte-for-byte or are out of order at data row " + std::to_string(i + 1));
        const auto f = fields<4>(row.substr(original.size() + 1));
        const auto& demand = stock.items[i];
        schedule.bind(demand.wave, f[0], f[3]);
        targets[i] = f[2] == demand.id ? i : stock.find_inventory(f[2]);
        if (f[1] != stock.items[targets[i]].location) fail("New location differs from its original inventory record");
    }
    require(!next_line(stream, buffer) && data.empty(), "Extra rows in group_result.csv");
    return {std::move(schedule), std::move(targets)};
}

static void verify_time_file(const Stock& stock, const Schedule& schedule, const std::vector<Task>& tasks,
                             const fs::path& file) {
    std::unordered_map<std::uint64_t, Seconds> pending;
    pending.reserve(tasks.size());
    for (const auto& t : tasks) pending.emplace(task_key(t.owner, t.zone), t.cost);
    auto stream = open_input(file);
    header(stream, TIME_HEADER);
    std::string row;
    while (next_line(stream, row)) {
        const auto f = fields<6>(row);
        const auto gr = schedule.by_name.find(f[1]);
        if (gr == schedule.by_name.end() || schedule.groups[gr->second].finish_text != f[0])
            fail("Invalid group/date key in timecost_result.csv");
        Index owner;
        if (f[2] == "1") {
            const auto w = stock.wave_index.find(f[3]);
            if (w == stock.wave_index.end() || schedule.of_wave[w->second] != gr->second)
                fail("Invalid wave/group key in a type-1 timecost");
            owner = w->second;
        } else {
            if (f[2] != "2" || !f[3].empty()) fail("Invalid type-2 timecost wave field or pick type");
            owner = static_cast<Index>(stock.waves.size()) + gr->second;
        }
        const auto zone = stock.zone_index.find(f[4]);
        if (zone == stock.zone_index.end()) fail("Unknown area in timecost_result.csv");
        const auto task = pending.find(task_key(owner, zone->second));
        if (task == pending.end()) fail("Duplicate or unexpected key in timecost_result.csv");
        Seconds cost = 0;
        const auto [end, err] = std::from_chars(f[5].data(), f[5].data() + f[5].size(), cost);
        if (err != std::errc{} || end != f[5].data() + f[5].size() || cost <= 0 || task->second != cost)
            fail("Declared timecost differs from recomputed positive walking time");
        pending.erase(task);
    }
    require(pending.empty(), "Missing keys in timecost_result.csv");
}

static void bind_requested_plan(const Stock& stock, const Schedule& actual, const std::vector<Index>& assigned,
                                const fs::path& waves, const fs::path& swaps) {
    const auto expected = read_schedule(stock, waves);
    for (Index w = 0; w < stock.waves.size(); ++w) {
        if (expected.of_wave[w] == MISSING) fail("Requested schedule omitted a wave");
        const auto& a = actual.groups[actual.of_wave[w]];
        const auto& e = expected.groups[expected.of_wave[w]];
        if (a.name != e.name || a.finish != e.finish) fail("Saved result differs from the requested wave plan");
    }
    if (read_swaps(stock, swaps) != assigned) fail("Saved inventory differs from the requested permutation");
}

static void statistics(const Stock& stock, const Schedule& schedule, const Stats& s, const fs::path& path) {
    auto out = open_output(path);
    out << "{\n"
        << "  \"demand_rows\": " << stock.items.size() << ",\n"
        << "  \"unique_original_ids\": " << stock.items.size() << ",\n"
        << "  \"coverage_rows\": " << stock.items.size() << ",\n"
        << "  \"distinct_inventory_targets\": " << stock.items.size() << ",\n"
        << "  \"wave_count\": " << stock.waves.size() << ",\n"
        << "  \"group_count\": " << schedule.groups.size() << ",\n"
        << "  \"max_group_waves\": " << s.max_waves << ",\n"
        << "  \"max_group_type2_pieces\": " << s.max_pieces << ",\n"
        << "  \"max_group_country_lines\": " << s.max_lines << ",\n"
        << "  \"max_wave_wait_seconds\": " << std::fixed << std::setprecision(9) << s.max_wait_ns / 1e9 << ",\n"
        << "  \"changed_inventory\": " << s.moved << ",\n"
        << "  \"changed_across_group\": " << s.moved_group << ",\n"
        << "  \"changed_across_area\": " << s.moved_area << ",\n"
        << "  \"changed_across_warehouse\": " << s.moved_warehouse << ",\n"
        << "  \"tasks\": " << s.tasks << ",\n"
        << "  \"type1_tasks\": " << s.fixed_tasks << ",\n"
        << "  \"type2_tasks\": " << s.tasks - s.fixed_tasks << ",\n"
        << "  \"type1_seconds\": " << s.fixed_seconds << ",\n"
        << "  \"type2_seconds\": " << s.total - s.fixed_seconds << ",\n"
        << "  \"total_seconds\": " << s.total << ",\n"
        << "  \"minimum_task_seconds\": " << s.min_task << ",\n"
        << "  \"maximum_task_seconds\": " << s.max_task << "\n}\n";
    out.close();
}

static Schedule reference_schedule(const Stock& stock, bool single) {
    Schedule schedule(stock.waves.size());
    std::vector<Index> order(stock.waves.size());
    std::iota(order.begin(), order.end(), Index{0});
    std::sort(order.begin(), order.end(), [&](Index a, Index b) {
        const auto& x = stock.waves[a];
        const auto& y = stock.waves[b];
        return std::tie(x.created.second, x.created.nanosecond, x.name) <
               std::tie(y.created.second, y.created.nanosecond, y.name);
    });
    Seconds last = -1;
    int id = 0, wave_count = 0;
    std::uint64_t pieces = 0;
    std::set<Text> lines;
    for (Index w : order) {
        const auto& wave = stock.waves[w];
        const auto t = wave.created.second;
        const auto finish = t - t % 3600 + ((t % 3600 || wave.created.nanosecond) ? 3600 : 0);
        if (single || finish != last || wave_count == 24 || pieces + wave.pieces > 85000 ||
            (lines.size() == 7 && !lines.contains(wave.line))) {
            ++id;
            pieces = 0;
            lines.clear();
            wave_count = 0;
            last = finish;
        }
        ++wave_count;
        pieces += wave.pieces;
        lines.insert(wave.line);
        schedule.bind(w, std::to_string(id), format_hour(finish));
    }
    return schedule;
}

static int run(const std::vector<fs::path>& args) {
    require(args.size() > 2, "Use the deliver.py CLI");
    const auto timer = std::chrono::steady_clock::now();
    Stock stock(args[2]);
    if (args[1] == fs::path("build")) {
        require(args.size() == 8, "build: source waves swaps group_result timecost_result stats");
        auto schedule = read_schedule(stock, args[3]);
        auto targets = read_swaps(stock, args[4]);
        Stats stats;
        validate_plan(stock, schedule, targets, stats);
        const auto tasks = compute_tasks(stock, schedule, targets, stats);
        write_group_file(stock, schedule, targets, args[5]);
        write_time_file(stock, schedule, tasks, args[6]);
        statistics(stock, schedule, stats, args[7]);
    } else if (args[1] == fs::path("verify")) {
        require(args.size() == 6 || args.size() == 8, "verify: source group_result timecost_result stats [waves swaps]");
        auto [schedule, targets] = read_group_file(stock, args[3]);
        Stats stats;
        validate_plan(stock, schedule, targets, stats);
        if (args.size() == 8) bind_requested_plan(stock, schedule, targets, args[6], args[7]);
        const auto tasks = compute_tasks(stock, schedule, targets, stats);
        verify_time_file(stock, schedule, tasks, args[4]);
        statistics(stock, schedule, stats, args[5]);
    } else if (args[1] == fs::path("references")) {
        require(args.size() == 4, "references: source output_directory");
        auto identity = read_swaps(stock, fs::path("-"));
        for (bool single : {true, false}) {
            auto schedule = reference_schedule(stock, single);
            Stats stats;
            validate_plan(stock, schedule, identity, stats);
            compute_tasks(stock, schedule, identity, stats);
            statistics(stock, schedule, stats, args[3] / (single ? "single.json" : "hourly_fifo.json"));
        }
    } else fail("Unknown operation");
    std::cout << "PASS " << args[1].string() << " ("
              << std::chrono::duration<double>(std::chrono::steady_clock::now() - timer).count() << " s)\n";
    return 0;
}

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    try {
        std::vector<fs::path> args(argv, argv + argc);
        return run(args);
    } catch (const std::exception& problem) {
        std::cerr << "FAIL: " << problem.what() << '\n';
        return 1;
    }
}
