// SHEIN F1. Geography-aware, feasible wave exchange with an exact route delta.
// Build with a C++20 compiler. See run_waves.ps1 for the standard workflow.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <numeric>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fs = std::filesystem;
using Seconds = std::int64_t;
using U64 = std::uint64_t;

static void require(bool valid, const std::string& why) {
    if (!valid) throw std::runtime_error(why);
}

static int integer(std::string_view text) {
    int result = 0;
    const auto parsed = std::from_chars(text.data(), text.data()+text.size(), result);
    require(parsed.ec == std::errc() && parsed.ptr == text.data()+text.size(), "bad integer: "+std::string(text));
    return result;
}

static Seconds date_seconds(std::string_view text) {
    if (text.size()>19) {
        require(text[19]=='.' && std::all_of(text.begin()+20,text.end(),[](char c){return c=='0';}),
                "non-integral seconds in F1 timestamp");
        text=text.substr(0,19);
    }
    require(text.size()==19, "expected YYYY-MM-DD HH:MM:SS");
    using namespace std::chrono;
    year_month_day ymd{year{integer(text.substr(0,4))},
                       month{static_cast<unsigned>(integer(text.substr(5,2)))},
                       day{static_cast<unsigned>(integer(text.substr(8,2)))}};
    require(ymd.ok(),"invalid calendar date");
    return sys_days{ymd}.time_since_epoch().count()*86400LL + integer(text.substr(11,2))*3600
           + integer(text.substr(14,2))*60 + integer(text.substr(17,2));
}

static std::string format_date(Seconds value) {
    using namespace std::chrono;
    const year_month_day d{sys_days{days{value/86400}}};
    std::ostringstream out;
    out<<std::setfill('0')<<std::setw(4)<<int(d.year())<<"-"<<std::setw(2)<<unsigned(d.month())
       <<"-"<<std::setw(2)<<unsigned(d.day())<<" "<<std::setw(2)<<(value/3600)%24<<":"
       <<std::setw(2)<<(value/60)%60<<":"<<std::setw(2)<<value%60;
    return out.str();
}

struct StringHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view value) const { return std::hash<std::string_view>{}(value); }
};

struct Symbols {
    std::unordered_map<std::string,int,StringHash,std::equal_to<>> ids;
    std::vector<std::string> names;
    int intern(std::string_view s) {
        auto found=ids.find(s);
        if (found!=ids.end()) return found->second;
        const int id=static_cast<int>(names.size());
        names.emplace_back(s);
        ids.emplace(names.back(),id);
        return id;
    }
    std::vector<int> lexical_order() const {
        std::vector<int> ids_sorted(names.size()), ranks(names.size());
        std::iota(ids_sorted.begin(),ids_sorted.end(),0);
        std::sort(ids_sorted.begin(),ids_sorted.end(),[&](int a,int b){return names[a]<names[b];});
        for (int i=0;i<int(names.size());++i) ranks[ids_sorted[i]]=i;
        return ranks;
    }
};

struct Position {
    int zone;
    int aisle;
    int shelf;
    int column;
    int end_shelf;
};

struct Wave {
    std::string name;
    int line=0;
    Seconds created=0;
    int items=0;
    Seconds fixed_seconds=0;
    int fixed_tasks=0;
    std::vector<int> fixed;
    std::vector<int> flexible;
};

struct InventoryOverlay {
    struct Entry {
        int to=-1, incoming=0, wave=-1, offset=-1, sku=-1, original_rank=-1;
    };
    Symbols identifiers,skus;
    std::vector<Entry> entries;
    std::vector<std::vector<int>> row_locations;

    void read(const fs::path& path) {
        std::ifstream file(path,std::ios::binary);
        require(file.good(),"cannot open inventory mapping");
        std::string line;std::getline(file,line);
        if (!line.empty() && line.back()=='\r') line.pop_back();
        if (line.starts_with("\xef\xbb\xbf")) line.erase(0,3);
        require(line=="inventory_id\tinventory_id_new","unexpected inventory mapping header");
        while (std::getline(file,line)) {
            if (!line.empty() && line.back()=='\r') line.pop_back();
            if (line.empty()) continue;
            const auto separator=line.find('\t');
            require(separator!=std::string::npos && separator>0 && separator+1<line.size() &&
                    line.find('\t',separator+1)==std::string::npos,"bad inventory mapping row");
            const int source=identifiers.intern(std::string_view(line).substr(0,separator));
            const int target=identifiers.intern(std::string_view(line).substr(separator+1));
            entries.resize(identifiers.names.size());
            require(entries[source].to<0 && entries[target].incoming==0,"mapping is not one to one");
            entries[source].to=target;
            ++entries[target].incoming;
        }
        for (const auto& entry:entries)
            require(entry.to>=0 && entry.incoming==1,"mapping is not a closed permutation");
    }
    void observe(std::string_view id,std::string_view sku,std::string_view type,int wave,int offset) {
        const auto found=identifiers.ids.find(id);
        if (found==identifiers.ids.end()) return;
        auto& entry=entries[found->second];
        require(type=="2"&&entry.wave<0,"moved inventory is not a unique original type-2 record");
        entry.wave=wave;
        entry.offset=offset;
        entry.sku=skus.intern(sku);
    }
    void apply(std::vector<Wave>& waves,const std::vector<int>& owner,const std::vector<Seconds>& finish,
               const fs::path& retention = {}) {
        for (auto& entry:entries) {
            require(entry.wave>=0 && entry.offset>=0,"mapped inventory ID absent from original source");
            entry.original_rank=row_locations.at(entry.wave).at(entry.offset);
        }
        for (const auto& source:entries) {
            const auto& target=entries.at(source.to);
            require(source.sku==target.sku,"inventory swap changed SKU");
            require(finish.at(owner.at(source.wave))==finish.at(owner.at(target.wave)),"cross-clock inventory swap");
            row_locations[source.wave][source.offset]=target.original_rank;
        }
        require(row_locations.size()==waves.size(),"overlay wave indexing failed");
        std::unordered_map<std::string,std::string> masks;
        if (!retention.empty()) {
            std::ifstream file(retention,std::ios::binary);
            std::string row;
            require(file.good() && std::getline(file,row) && row=="F1-MARKET-RETENTION-01","bad retention format");
            while(std::getline(file,row)) {
                auto tab=row.find('\t');
                require(tab!=row.npos && masks.emplace(row.substr(0,tab),row.substr(tab+1)).second,"bad retention wave");
            }
            require(masks.size()==waves.size(),"retention wave count mismatch");
        }
        for (int i=0;i<int(waves.size());++i) {
            auto& points=row_locations[i];
            require(int(points.size())==waves[i].items,"inventory demand coverage changed");
            if (!masks.empty()) {
                const auto& mask=masks.at(waves[i].name);
                require(mask.size()==points.size(),"retention must cover every original type-2 demand");
                std::size_t retained=0;
                for(std::size_t j=0;j<mask.size();++j) {
                    require(mask[j]=='0'||mask[j]=='1',"invalid retention bit");
                    if(mask[j]=='1')points[retained++]=points[j];
                }
                points.resize(retained);
            }
            std::sort(points.begin(),points.end());
            points.erase(std::unique(points.begin(),points.end()),points.end());
            waves[i].flexible=std::move(points);
        }
    }
};

static bool digits(std::string_view s) {
    return !s.empty() && std::all_of(s.begin(),s.end(),[](char c){return c>='0'&&c<='9';});
}

struct Input {
    std::vector<Position> positions;
    std::vector<Wave> waves;
    Symbols wave_ids;
    int line_count=0;
    Seconds rows=0, fixed_seconds=0, single_seconds=0;
    int fixed_tasks=0, single_tasks=0;
    int projected_real_positions=0;

    int edge(int before,int after) const {
        if (after<0) return 0;
        const int start_cost=projected_real_positions>0 && after<projected_real_positions ? 0 : 60;
        if (before<0) return start_cost;
        const auto& a=positions[before];
        const auto& b=positions[after];
        if (a.zone!=b.zone) return start_cost;
        if (a.shelf<0 || b.shelf<0) return 0;
        if (a.aisle!=b.aisle)
            return 11*std::abs(a.aisle-b.aisle)+3*((a.end_shelf-a.shelf)+(b.end_shelf-b.shelf));
        if (a.shelf!=b.shelf) return 3*std::abs(a.shelf-b.shelf);
        if (a.column<0 || b.column<0) return 0;
        return 2*std::abs(a.column-b.column);
    }

    std::pair<Seconds,int> sorted_cost(const std::vector<int>& locations) const {
        Seconds total=0;
        int previous=-1, tasks=0;
        for (int current:locations) {
            total+=edge(previous,current);
            if (previous<0 || positions[previous].zone!=positions[current].zone) ++tasks;
            previous=current;
        }
        return {total,tasks};
    }
};

static std::vector<std::vector<int>> forced_zones(const fs::path& file,const Input& in,
                                                  const InventoryOverlay& overlay) {
    std::ifstream stream(file,std::ios::binary);
    std::string row;
    require(stream.good()&&std::getline(stream,row)&&row=="F1-MARKET-RETENTION-01","invalid forced-zone file");
    std::vector<std::vector<int>> result(in.waves.size());
    std::vector<bool> seen(in.waves.size());
    while(std::getline(stream,row)) {
        auto sep=row.find('\t');require(sep!=row.npos,"malformed forced-zone vector");
        int w=in.wave_ids.ids.at(row.substr(0,sep));
        require(!seen[w]&&row.size()-sep-1==overlay.row_locations[w].size(),"forced-zone demand count mismatch");
        seen[w]=true;auto& zones=result[w];
        for(std::size_t i=0;i<overlay.row_locations[w].size();++i) {
            char choice=row[sep+1+i];require(choice=='0'||choice=='1',"bad zone indicator");
            if(choice=='1')zones.push_back(in.positions[overlay.row_locations[w][i]].zone);
        }
        std::sort(zones.begin(),zones.end());zones.erase(std::unique(zones.begin(),zones.end()),zones.end());
    }
    require(std::count(seen.begin(),seen.end(),true)==int(in.waves.size()),"missing forced-zone wave");
    return result;
}

static void charge_projected_zones(Input& in,const std::vector<std::vector<int>>& zones) {
    int highest=-1;
    for(auto const& position:in.positions)highest=std::max(highest,position.zone);
    in.projected_real_positions=int(in.positions.size());
    for(int z=0;z<=highest;++z)in.positions.push_back({highest+1+z,0,0,0,0});
    for(int w=0;w<int(in.waves.size());++w) {
        auto& points=in.waves[w].flexible;
        for(int p:points)require(std::binary_search(zones[w].begin(),zones[w].end(),in.positions[p].zone),
                                 "an explicit point lacks the area charge");
        for(int z:zones[w])points.push_back(in.projected_real_positions+z);
    }
}

static Input read_tsv(const fs::path& path,InventoryOverlay* overlay=nullptr) {
    std::ifstream file(path,std::ios::binary);
    require(file.good(),"cannot read original TSV");
    std::string line;
    std::getline(file,line);
    require(line.find("wellen_code\tsku_code\tnational_line_type\tcreate_time\tinventory_id\tpackage_goods_type\tlocation_nm\tsub_warehouse_id\tarea_id\tmax_shelf_num\tmax_col_num")!=std::string::npos,
            "unexpected F1 input schema");
    Input in;
    Symbols warehouses,areas,lines,middle_names,cell_names;
    std::unordered_map<U64,int> zones, raw_ids, end_shelves;
    struct Raw {int zone,middle,cell;};
    std::vector<Raw> raw;
    raw_ids.reserve(900000);
    while (std::getline(file,line)) {
        if (!line.empty() && line.back()=='\r') line.pop_back();
        std::string_view row(line);
        std::array<std::string_view,11> f;
        std::size_t start=0;
        for (int j=0;j<10;++j) {
            const std::size_t end=row.find('\t',start);
            require(end!=row.npos,"short input row");
            f[j]=row.substr(start,end-start); start=end+1;
        }
        f[10]=row.substr(start);
        const int wave=in.wave_ids.intern(f[0]);
        if (wave==static_cast<int>(in.waves.size())) {
            Wave w; w.name=std::string(f[0]); w.line=lines.intern(f[2]); w.created=date_seconds(f[3]);
            in.waves.push_back(std::move(w));
        }
        const int warehouse=warehouses.intern(f[7]), area=areas.intern(f[8]);
        const U64 zone_key=(U64(warehouse)<<32)|unsigned(area);
        const int zone=zones.try_emplace(zone_key,static_cast<int>(zones.size())).first->second;
        const auto dash1=f[6].find('-'), dash2=f[6].find('-',dash1+1);
        require(dash1!=f[6].npos&&dash2!=f[6].npos,"bad location segments");
        const auto midtext=f[6].substr(dash1+1,dash2-dash1-1);
        const int mid=middle_names.intern(midtext), cell=cell_names.intern(f[6].substr(dash2+1));
        require(mid<65536 && cell<65536,"location type code overflow");
        const U64 key=(U64(zone)<<32)|(unsigned(mid)<<16)|unsigned(cell);
        auto [it,added]=raw_ids.try_emplace(key,static_cast<int>(raw.size()));
        if (added) raw.push_back({zone,mid,cell});
        const int loc=it->second;
        if (midtext.size()>=2 && digits(midtext.substr(0,2))) {
            const int aisle=integer(midtext.substr(0,2));
            int& bound=end_shelves[(U64(zone)<<16)|unsigned(aisle)];
            bound=std::max(bound,integer(f[9]));
        }
        if (overlay) overlay->observe(f[4],f[1],f[5],wave,int(in.waves[wave].flexible.size()));
        if (f[5]=="1") in.waves[wave].fixed.push_back(loc);
        else if (f[5]=="2") { in.waves[wave].flexible.push_back(loc); ++in.waves[wave].items; }
        else throw std::runtime_error("invalid picking type");
        ++in.rows;
    }
    const auto middle_order=middle_names.lexical_order(), cell_order=cell_names.lexical_order();
    std::vector<int> order(raw.size()), remap(raw.size());
    std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](int a,int b){
        const auto &x=raw[a],&y=raw[b];
        return std::tie(x.zone,middle_order[x.middle],cell_order[x.cell])<
               std::tie(y.zone,middle_order[y.middle],cell_order[y.cell]);
    });
    in.positions.reserve(raw.size());
    for (int loc:order) {
        const auto& r=raw[loc];
        std::string_view m=middle_names.names[r.middle], c=cell_names.names[r.cell];
        const int aisle=m.size()>=2&&digits(m.substr(0,2))?integer(m.substr(0,2)):-1;
        const int shelf=m.size()==4&&digits(m)?integer(m.substr(2,2)):-1;
        const int col=c.size()==2&&digits(c)?c[1]-'0':-1;
        const int end=aisle<0?0:end_shelves.at((U64(r.zone)<<16)|unsigned(aisle));
        remap[loc]=static_cast<int>(in.positions.size());
        in.positions.push_back({r.zone,aisle,shelf,col,end});
    }
    for (auto& w:in.waves) {
        for (auto* points:{&w.fixed,&w.flexible}) {
            for (int& p:*points) p=remap[p];
            if (overlay && points==&w.flexible) overlay->row_locations.push_back(*points);
            std::sort(points->begin(),points->end());
            points->erase(std::unique(points->begin(),points->end()),points->end());
        }
        auto [fc,ft]=in.sorted_cost(w.fixed); auto [vc,vt]=in.sorted_cost(w.flexible);
        w.fixed_seconds=fc;w.fixed_tasks=ft;
        in.fixed_seconds+=fc; in.fixed_tasks+=ft;
        in.single_seconds+=fc+vc; in.single_tasks+=ft+vt;
        std::vector<int>().swap(w.fixed);
    }
    in.line_count=static_cast<int>(lines.names.size());
    std::cout<<"source rows "<<in.rows<<" waves "<<in.waves.size()<<" canonical locations "<<in.positions.size()
             <<" fixed "<<in.fixed_seconds<<" single "<<in.single_seconds<<" tasks "<<in.single_tasks<<std::endl;
    return in;
}

// A short hierarchy over 64-bit words lets addition and removal consult the
// predecessor and successor in the canonical warehouse route without a scan.
struct OrderedOccupancy {
    std::vector<std::vector<U64>> level;
    explicit OrderedOccupancy(int n) {
        std::size_t words=(n+63)/64;
        while (true) {
            level.emplace_back(words,0); if (words==1) break; words=(words+63)/64;
        }
    }
    void assign(int p,bool present) {
        for (auto& words:level) {
            const int slot=p/64;
            U64& word=words[slot];
            const U64 flag=U64(1)<<(p%64);
            const bool was_nonempty=word!=0;
            if (present) word|=flag; else word&=~flag;
            if ((word!=0)==was_nonempty) return;
            p=slot;
        }
    }
    int previous(int p,int k=0) const {
        const int slot=p/64,bit=p%64;
        const U64 word=level[k][slot]&((U64(1)<<bit)-1);
        if (word) return slot*64+63-std::countl_zero(word);
        if (k+1==int(level.size())) return -1;
        const int earlier=previous(slot,k+1);
        return earlier<0?-1:earlier*64+63-std::countl_zero(level[k][earlier]);
    }
    int next(int p,int k=0) const {
        const int slot=p/64,bit=p%64;
        const U64 word=level[k][slot]&((~U64(1))<<bit);
        if (word) return slot*64+std::countr_zero(word);
        if (k+1==int(level.size())) return -1;
        const int later=next(slot,k+1);
        return later<0?-1:later*64+std::countr_zero(level[k][later]);
    }
};

struct Group {
    Seconds finish, cost=0;
    int item_count=0, different_lines=0, wave_count=0;
    std::vector<int> line_counts;
    std::vector<uint8_t> visits;
    OrderedOccupancy active;
    Group(Seconds end,const Input& in):finish(end),line_counts(in.line_count,0),
        visits(in.positions.size(),0),active(static_cast<int>(in.positions.size())){}

    bool allows_replacement(const Input& in,int departing,int entering) const {
        const int count=wave_count+(entering>=0)-(departing>=0);
        if (count<0 || count>24) return false;
        const Wave* add=entering<0?nullptr:&in.waves[entering];
        const Wave* remove=departing<0?nullptr:&in.waves[departing];
        if (add && (finish<add->created || finish-add->created>43200)) return false;
        const int size=item_count+(add?add->items:0)-(remove?remove->items:0);
        if (size>85000 || (count && size<1)) return false;
        int lines=different_lines;
        if (remove && (!add || remove->line!=add->line) && line_counts[remove->line]==1) --lines;
        if (add && (!remove || remove->line!=add->line) && line_counts[add->line]==0) ++lines;
        return lines<=7;
    }
    int insertion(const Input& in,const Wave& wave) const {
        int delta=0,last_inserted=-1;
        for (int p:wave.flexible) {
            if (visits[p]) continue;
            const int left=std::max(last_inserted,active.previous(p)),right=active.next(p);
            delta+=in.edge(left,p)+in.edge(p,right)-in.edge(left,right);
            last_inserted=p;
        }
        return delta;
    }
    int removal(const Input& in,const Wave& wave) const {
        int delta=0,last_removed=-2,last_surviving=-1;
        for (int p:wave.flexible) {
            if (visits[p]!=1) continue;
            int left=active.previous(p);
            if (left==last_removed) left=last_surviving;
            const int right=active.next(p);
            delta+=in.edge(left,right)-in.edge(left,p)-in.edge(p,right);
            last_removed=p; last_surviving=left;
        }
        return delta;
    }
    // Read-only exact route change for replacing one wave. Shared stops
    // cancel before looking up neighbors; the remaining toggles are traversed
    // in route order, so no copy of the (multi-million slot) group is needed.
    int replacement(const Input& in,const Wave& outgoing,const Wave& incoming) const {
        const auto& gone=outgoing.flexible;const auto& come=incoming.flexible;
        std::size_t i=0,j=0;
        int last_inserted=-1,last_removed=-2,last_surviving=-1,delta=0;
        while (i<gone.size()||j<come.size()) {
            const int a=i<gone.size()?gone[i]:std::numeric_limits<int>::max();
            const int b=j<come.size()?come[j]:std::numeric_limits<int>::max();
            if (a==b) {++i;++j;continue;}
            const bool adding=b<a;
            const int position=adding?come[j++]:gone[i++];
            if (adding ? visits[position]!=0 : visits[position]!=1) continue;
            int before=active.previous(position);
            if (before==last_removed) before=last_surviving;
            before=std::max(before,last_inserted);
            const int after=active.next(position);
            const int edge_change=in.edge(before,position)+in.edge(position,after)-in.edge(before,after);
            if (adding) {
                delta+=edge_change;last_inserted=position;
            } else {
                delta-=edge_change;last_removed=position;last_surviving=before;
            }
        }
        return delta;
    }
    void update(const Input& in,const Wave& wave,bool adding) {
        const int unit=adding?1:-1;
        wave_count+=unit; item_count+=unit*wave.items;
        int& line=line_counts[wave.line];
        if (adding && line==0) ++different_lines;
        line+=unit;
        if (!adding && line==0) --different_lines;
        for (int p:wave.flexible) {
            auto& n=visits[p];
            if (adding) {
                if (n++>0) continue;
            } else {
                if (!n) throw std::runtime_error("negative location occupancy");
                if (--n>0) continue;
            }
            const int previous=active.previous(p),next=active.next(p);
            cost+=unit*(in.edge(previous,p)+in.edge(p,next)-in.edge(previous,next));
            active.assign(p,adding);
        }
    }
};

struct Plan {
    std::vector<int> assignment;
    std::vector<Seconds> finishes;
};

static Plan read_plan(const fs::path& path,const Input& in) {
    std::ifstream f(path); require(f.good(),"cannot read seed CSV");
    std::string line; std::getline(f,line);
    require(line.find("wellen_code,group,group_finish_time")!=std::string::npos,"unexpected plan columns");
    Plan p; p.assignment.assign(in.waves.size(),-1);
    std::unordered_map<int,int> groups;
    while (std::getline(f,line)) {
        if (!line.empty()&&line.back()=='\r') line.pop_back();
        if (line.empty()) continue;
        const auto a=line.find(','),b=line.find(',',a+1);
        require(a!=line.npos&&b!=line.npos,"invalid plan row");
        const auto name=line.substr(0,a);
        const auto id=in.wave_ids.ids.find(name); require(id!=in.wave_ids.ids.end(),"unknown wave");
        int wave=id->second;
        require(p.assignment[wave]<0,"duplicate wave in seed");
        const int key=integer(std::string_view(line).substr(a+1,b-a-1));
        const Seconds finish=date_seconds(std::string_view(line).substr(b+1));
        require(finish%3600==0,"non-hourly group finish");
        auto [it,added]=groups.try_emplace(key,static_cast<int>(groups.size()));
        if (added) p.finishes.push_back(finish);
        else require(p.finishes[it->second]==finish,"group has inconsistent finish");
        p.assignment[wave]=it->second;
    }
    require(std::find(p.assignment.begin(),p.assignment.end(),-1)==p.assignment.end(),"seed missing waves");
    return p;
}

struct ScoredMove {
    int estimate, first, second, target;
};

struct Packet {
    int estimate=0, size=0;
    std::array<int,4> wave{-1,-1,-1,-1};
    std::array<int,4> destination{-1,-1,-1,-1};
};

struct Search {
    const Input& in;
    const std::vector<Seconds> ends;
    std::vector<Group> groups;
    std::vector<int> owner;
    std::vector<Seconds> locked_end;
    Seconds selected_finish=-1;
    explicit Search(const Input& data,const Plan& seed,bool lock_finish=false,Seconds only_finish=-1):
        in(data),ends(seed.finishes),selected_finish(only_finish) {
        if (lock_finish) for (int g:seed.assignment) locked_end.push_back(ends[g]);
        if (selected_finish>=0)
            require(std::find(ends.begin(),ends.end(),selected_finish)!=ends.end(),"requested finish absent from seed");
        restore(seed.assignment);
    }
    bool active_group(int g) const {return selected_finish<0 || ends[g]==selected_finish;}
    bool permits_clock(int wave,int destination) const {
        return locked_end.empty() || locked_end[wave]==ends[destination];
    }
    void restore(const std::vector<int>& next) {
        groups.clear(); groups.reserve(ends.size());
        for (Seconds t:ends) groups.emplace_back(t,in);
        owner=next;
        for (int i=0;i<int(owner.size());++i) {
            auto& g=groups.at(owner[i]);
            require(permits_clock(i,owner[i])&&g.allows_replacement(in,-1,i),"infeasible input assignment");
            g.update(in,in.waves[i],true);
        }
    }
    Seconds total() const {
        Seconds value=in.fixed_seconds;
        for (const auto& g:groups) value+=g.cost;
        return value;
    }
    bool move_allowed(int a,int b,int to) const {
        const int from=owner[a];
        return from!=to && active_group(from) && active_group(to) && permits_clock(a,to) && (b<0 || permits_clock(b,from))
               && groups[from].allows_replacement(in,a,b) && groups[to].allows_replacement(in,b,a);
    }
    bool try_move(int a,int b,int to,bool force=false) {
        const int from=owner[a];
        if (!move_allowed(a,b,to)) return false;
        auto& x=groups[from]; auto& y=groups[to];
        const Seconds old=x.cost+y.cost;
        x.update(in,in.waves[a],false);
        if (b>=0) y.update(in,in.waves[b],false);
        const Seconds candidate=x.cost+y.cost+y.insertion(in,in.waves[a])
                                +(b<0?0:x.insertion(in,in.waves[b]));
        if (force || candidate<old) {
            y.update(in,in.waves[a],true);
            if (b>=0) {x.update(in,in.waves[b],true);owner[b]=from;}
            owner[a]=to;
            require(x.cost+y.cost==candidate,"route delta failed independent update");
            return true;
        }
        x.update(in,in.waves[a],true);
        if (b>=0) y.update(in,in.waves[b],true);
        require(x.cost+y.cost==old,"failed to undo rejected move");
        return false;
    }
    bool packet_allowed(const Packet& packet, const std::vector<bool>& touched,
                        std::array<int,4>& affected, int& group_count) const {
        group_count=0;
        for (int j=0;j<packet.size;++j) {
            const int id=packet.wave[j], from=owner[id], to=packet.destination[j];
            if (touched[from] || touched[to] || from==to || !active_group(from) || !active_group(to) || !permits_clock(id,to) ||
                ends[to]<in.waves[id].created || ends[to]-in.waves[id].created>43200) return false;
            if (std::find(affected.begin(),affected.begin()+group_count,from)==affected.begin()+group_count)
                affected[group_count++]=from;
        }
        // Packets are cycles or paired exchanges; every destination is an origin.
        for (int j=0;j<group_count;++j) {
            const int g=affected[j];
            int count=groups[g].wave_count, qty=groups[g].item_count, distinct=groups[g].different_lines;
            std::array<int,8> changed_lines{}, changes{};
            int nlines=0;
            for (int i=0;i<packet.size;++i) {
                const int id=packet.wave[i];
                const int coefficient=(packet.destination[i]==g)-(owner[id]==g);
                if (!coefficient) continue;
                count+=coefficient; qty+=coefficient*in.waves[id].items;
                const int line=in.waves[id].line;
                int at=0;while (at<nlines && changed_lines[at]!=line) ++at;
                if (at==nlines) changed_lines[nlines++]=line;
                changes[at]+=coefficient;
            }
            if (count<0 || count>24 || qty>85000 || (count && qty<1)) return false;
            for (int i=0;i<nlines;++i) {
                const int previous=groups[g].line_counts[changed_lines[i]], after=previous+changes[i];
                distinct+=(after>0)-(previous>0);
            }
            if (distinct>7) return false;
        }
        return true;
    }
    bool apply_packet(const Packet& packet,const std::array<int,4>& affected,int group_count) {
        Seconds before=0, after=0;
        for (int i=0;i<group_count;++i) before+=groups[affected[i]].cost;
        for (int i=0;i<packet.size;++i) {
            const int w=packet.wave[i];
            groups[owner[w]].update(in,in.waves[w],false);
        }
        for (int i=0;i<packet.size;++i)
            groups[packet.destination[i]].update(in,in.waves[packet.wave[i]],true);
        for (int i=0;i<group_count;++i) after+=groups[affected[i]].cost;
        if (after<before) {
            for (int i=0;i<packet.size;++i) owner[packet.wave[i]]=packet.destination[i];
            return true;
        }
        for (int i=0;i<packet.size;++i)
            groups[packet.destination[i]].update(in,in.waves[packet.wave[i]],false);
        for (int i=0;i<packet.size;++i) {
            const int w=packet.wave[i];
            groups[owner[w]].update(in,in.waves[w],true);
        }
        return false;
    }
    int packet_descent(const std::vector<int>& insertion,const std::vector<int>& removal,
                       std::vector<bool>& touched,int exact_limit,int optimistic_limit) {
        const int n=int(owner.size()), k=int(groups.size());
        std::vector<std::vector<int>> arcs(k*k);
        auto marginal = [&](int w,int target) {return removal[w]+insertion[w*k+target];};
        for (int w=0;w<n;++w) for (int g=0;g<k;++g)
            if (owner[w]!=g && active_group(owner[w]) && active_group(g) && permits_clock(w,g)
                && ends[g]>=in.waves[w].created && ends[g]-in.waves[w].created<=43200)
                arcs[owner[w]*k+g].push_back(w);
        for (int from=0;from<k;++from) for (int to=0;to<k;++to) {
            auto& waves=arcs[from*k+to];
            std::sort(waves.begin(),waves.end(),[&](int a,int b){
                return std::pair{marginal(a,to),a}<std::pair{marginal(b,to),b};
            });
            if (waves.size()>5) waves.resize(5);
        }
        std::vector<Packet> packets; packets.reserve(200000);
        auto add_packet=[&](std::array<int,4> waves,std::array<int,4> target,int size){
            int estimate=0;
            for (int i=0;i<size;++i) estimate+=marginal(waves[i],target[i]);
            if (estimate<=optimistic_limit) packets.push_back({estimate,size,waves,target});
        };
        for (int a=0;a<k;++a) for (int b=a+1;b<k;++b) {
            const auto& ab=arcs[a*k+b]; const auto& ba=arcs[b*k+a];
            if (ab.empty() || ba.empty()) continue;
            for (int i=0;i<int(ab.size());++i) for (int j=0;j<int(ba.size());++j) {
                for (int i2=i+1;i2<int(ab.size());++i2) {
                    if (groups[b].wave_count<24)
                        add_packet({ab[i],ab[i2],ba[j],-1},{b,b,a,-1},3);
                    for (int j2=j+1;j2<int(ba.size());++j2)
                        add_packet({ab[i],ab[i2],ba[j],ba[j2]},{b,b,a,a},4);
                }
                if (groups[a].wave_count<24) for (int j2=j+1;j2<int(ba.size());++j2)
                    add_packet({ba[j],ba[j2],ab[i],-1},{a,a,b,-1},3);
            }
            for (int c=b+1;c<k;++c) {
                for (int direction=0;direction<2;++direction) {
                    const int middle=direction?c:b, last=direction?b:c;
                    const auto& x=arcs[a*k+middle];
                    const auto& y=arcs[middle*k+last];
                    const auto& z=arcs[last*k+a];
                    const int nx=std::min(3,int(x.size())),ny=std::min(3,int(y.size())),nz=std::min(3,int(z.size()));
                    for (int ix=0;ix<nx;++ix) for (int iy=0;iy<ny;++iy) for (int iz=0;iz<nz;++iz)
                        add_packet({x[ix],y[iy],z[iz],-1},{middle,last,a,-1},3);
                }
            }
        }
        std::sort(packets.begin(),packets.end(),[](const Packet& a,const Packet& b){
            return std::tie(a.estimate,a.size,a.wave,a.destination)<std::tie(b.estimate,b.size,b.wave,b.destination);
        });
        int accepted=0, attempts=0;
        for (const auto& packet:packets) {
            std::array<int,4> affected{}; int group_count=0;
            if (!packet_allowed(packet,touched,affected,group_count)) continue;
            if (++attempts>exact_limit) break;
            if (apply_packet(packet,affected,group_count)) {
                for (int i=0;i<group_count;++i) touched[affected[i]]=true;
                ++accepted;
            }
        }
        return accepted;
    }
    int descent(int threads,int exact_limit,bool wide,int explicit_pair_limit=0) {
        const int n=static_cast<int>(owner.size()), k=static_cast<int>(groups.size());
        const int infeasible=600000000;
        std::vector<int> insertion(n*k,infeasible), removal(n);
        std::atomic<int> next{0};
        auto worker=[&]{
            for (;;) {
                const int w=next.fetch_add(1,std::memory_order_relaxed);
                if (w>=n) break;
                if (!active_group(owner[w])) continue;
                const auto& wave=in.waves[w];
                removal[w]=groups[owner[w]].removal(in,wave);
                for (int g=0;g<k;++g) {
                    if (g==owner[w]||!active_group(g)||!permits_clock(w,g)||ends[g]<wave.created||ends[g]-wave.created>43200) continue;
                    insertion[w*k+g]=groups[g].insertion(in,wave);
                }
            }
        };
        std::vector<std::thread> pool;
        for (int t=1;t<threads;++t) pool.emplace_back(worker);
        worker(); for (auto& t:pool) t.join();
        std::vector<ScoredMove> candidates;
        candidates.reserve(n*100);
        for (int a=0;a<n;++a) {
            const int from=owner[a];
            for (int to=0;to<k;++to) {
                if (insertion[a*k+to]==infeasible || !move_allowed(a,-1,to)) continue;
                const int estimate=removal[a]+insertion[a*k+to];
                if (estimate<0) candidates.push_back({estimate,a,-1,to});
            }
            for (int b=a+1;b<n;++b) {
                const int to=owner[b];
                if (from==to||insertion[a*k+to]==infeasible||insertion[b*k+from]==infeasible) continue;
                const int estimate=removal[a]+removal[b]+insertion[a*k+to]+insertion[b*k+from];
                if ((explicit_pair_limit||estimate<0) && move_allowed(a,b,to))
                    candidates.push_back({estimate,a,b,to});
            }
        }
        const auto ordering=[](const auto& a,const auto& b){
            return std::tie(a.estimate,a.first,a.second,a.target)<std::tie(b.estimate,b.first,b.second,b.target);
        };
        std::sort(candidates.begin(),candidates.end(),ordering);
        if (explicit_pair_limit>0) {
            const int possible=int(candidates.size());
            if (possible>explicit_pair_limit) candidates.resize(explicit_pair_limit);
            std::atomic<int> next_test{0};
            auto test_pairs=[&]{
                for (;;) {
                    const int c=next_test.fetch_add(1,std::memory_order_relaxed);
                    if (c>=int(candidates.size())) break;
                    auto& m=candidates[c];
                    if (m.second<0) continue;
                    const auto& a=in.waves[m.first];const auto& b=in.waves[m.second];
                    m.estimate=groups[owner[m.first]].replacement(in,a,b) + groups[m.target].replacement(in,b,a);
                }
            };
            std::vector<std::thread> testers;
            for (int t=1;t<threads;++t) testers.emplace_back(test_pairs);
            test_pairs();for (auto& thread:testers) thread.join();
            const int tested=int(candidates.size());
            candidates.erase(std::remove_if(candidates.begin(),candidates.end(),[](const auto& candidate){
                return candidate.estimate>=0;
            }),candidates.end());
            std::sort(candidates.begin(),candidates.end(),ordering);
            std::cout<<"exact-neighbor tests "<<tested<<"/"<<possible<<" improvements "<<candidates.size()<<std::endl;
        }
        std::vector<bool> touched(k,false);
        int attempts=0,accepted=0;
        if (wide) accepted+=packet_descent(insertion,removal,touched,std::max(1,exact_limit/3),
                                          explicit_pair_limit?18000:1500);
        for (const auto& m:candidates) {
            const int from=owner[m.first],to=m.target;
            if (touched[from]||touched[to]) continue;
            if (m.second>=0 && owner[m.second]!=to) continue;
            if (++attempts>exact_limit) break;
            if (try_move(m.first,m.second,to)) {
                touched[from]=touched[to]=true; ++accepted;
            }
        }
        return accepted;
    }
    int soft_cost(int left,int right,int from,int to) const {
        const auto& a=in.waves[from]; const auto& b=in.waves[to];
        const auto penalty=[&](const Group& g,const Wave& removed,const Wave& added) {
            int lines=g.different_lines;
            if (removed.line!=added.line)
                lines+=(g.line_counts[added.line]==0)-(g.line_counts[removed.line]==1);
            const int overflow=std::max(0,g.item_count+added.items-removed.items-85000);
            if (lines>9 || overflow>14000) return 100000000;
            return 12000*std::max(0,lines-7)+2*overflow;
        };
        return penalty(groups[left],a,b)+penalty(groups[right],b,a);
    }
    void exchange_unchecked(int a,int b) {
        const int left=owner[a],right=owner[b];
        groups[left].update(in,in.waves[a],false);
        groups[right].update(in,in.waves[b],false);
        groups[left].update(in,in.waves[b],true);
        groups[right].update(in,in.waves[a],true);
        owner[a]=right;owner[b]=left;
    }
    Seconds pair_sequence(int left,int right,std::vector<int> x,std::vector<int> y,
                          int depth,int pass,int salt) {
        auto& A=groups[left]; auto& B=groups[right];
        const Seconds initial=A.cost+B.cost;
        Seconds best=initial; std::size_t prefix=0;
        std::vector<std::pair<int,int>> series;
        std::mt19937 random(unsigned(salt)+unsigned(193*left+1543*right+4919*pass));
        struct Proposal {int estimate,penalty,from,to;};
        for (int step=0;step<depth && !x.empty() && !y.empty();++step) {
            std::vector<int> dx,dy;
            dx.reserve(x.size());dy.reserve(y.size());
            for (int i:x) dx.push_back(A.removal(in,in.waves[i])+B.insertion(in,in.waves[i]));
            for (int j:y) dy.push_back(B.removal(in,in.waves[j])+A.insertion(in,in.waves[j]));
            std::vector<Proposal> ranked;
            for (int i=0;i<int(x.size());++i) for (int j=0;j<int(y.size());++j) {
                const int penalty=soft_cost(left,right,x[i],y[j]);
                if (penalty>=100000000) continue;
                const int jitter=pass>0?int(random()%600):0;
                ranked.push_back({dx[i]+dy[j]+penalty+jitter,penalty,x[i],y[j]});
            }
            const int count=std::min(12,int(ranked.size()));
            if (!count) break;
            std::partial_sort(ranked.begin(),ranked.begin()+count,ranked.end(),[](const auto& a,const auto& b){
                return std::tie(a.estimate,a.from,a.to)<std::tie(b.estimate,b.from,b.to);
            });
            int best_score=std::numeric_limits<int>::max(),chosen=0,expected=0;
            for (int i=0;i<count;++i) {
                const auto& p=ranked[i];
                const int change=A.replacement(in,in.waves[p.from],in.waves[p.to])
                                +B.replacement(in,in.waves[p.to],in.waves[p.from]);
                const int adjusted=change+p.penalty+(pass>0?int(random()%220):0);
                if (adjusted<best_score) {best_score=adjusted;chosen=i;expected=change;}
            }
            const auto win=ranked[chosen];
            const Seconds old=A.cost+B.cost;
            exchange_unchecked(win.from,win.to);
            require(A.cost+B.cost-old==expected,"exact replacement mismatch in pair sequence");
            series.emplace_back(win.from,win.to);
            x.erase(std::find(x.begin(),x.end(),win.from));
            y.erase(std::find(y.begin(),y.end(),win.to));
            if (A.different_lines<=7&&B.different_lines<=7&&A.item_count<=85000&&B.item_count<=85000
                && A.item_count>0&&B.item_count>0 && A.cost+B.cost<best) {
                best=A.cost+B.cost;prefix=series.size();
            }
            if (step>=3 && A.cost+B.cost-best>40000) break;
        }
        for (std::size_t i=series.size();i>prefix;--i)
            exchange_unchecked(series[i-1].first,series[i-1].second);
        require(A.cost+B.cost==best&&A.different_lines<=7&&B.different_lines<=7&&
                A.item_count<=85000&&B.item_count<=85000,"pair recombination failed to restore a feasible prefix");
        return initial-best;
    }
    std::pair<int,Seconds> recombine(int pass,int pair_budget,int depth,int threads,unsigned random_seed) {
        const int n=int(owner.size()),k=int(groups.size());
        std::vector<int> marginal(n*k,std::numeric_limits<int>::max()/4);
        std::atomic<int> work{0};
        auto assess=[&]{
            for (;;) {
                const int w=work.fetch_add(1,std::memory_order_relaxed);
                if (w>=n) break;
                const int from=owner[w], removal=groups[from].removal(in,in.waves[w]);
                for (int to=0;to<k;++to) {
                    if (to==from || !active_group(from) || !active_group(to) || ends[from]!=ends[to]) continue;
                    marginal[w*k+to]=removal+groups[to].insertion(in,in.waves[w]);
                }
            }
        };
        std::vector<std::thread> workers;
        for (int t=1;t<threads;++t) workers.emplace_back(assess);
        assess();for(auto& t:workers)t.join();
        struct Pair {int a,b,priority;};
        std::vector<Pair> all;
        for (int a=0;a<k;++a) for(int b=a+1;b<k;++b) {
            if (!active_group(a) || !active_group(b) || ends[a]!=ends[b] || !groups[a].wave_count || !groups[b].wave_count) continue;
            std::vector<int> x,y;
            for (int w=0;w<n;++w) {
                if (owner[w]==a) x.push_back(marginal[w*k+b]);
                if (owner[w]==b) y.push_back(marginal[w*k+a]);
            }
            std::sort(x.begin(),x.end());std::sort(y.begin(),y.end());
            const int m=std::min({5,int(x.size()),int(y.size())});
            int sum=0;for(int i=0;i<m;++i) sum+=x[i]+y[i];
            all.push_back({a,b,sum/m});
        }
        std::sort(all.begin(),all.end(),[](const Pair& a,const Pair& b){
            return std::tie(a.priority,a.a,a.b)<std::tie(b.priority,b.a,b.b);
        });
        const int target=std::min(pair_budget,int(all.size())), priority=target*2/3;
        std::mt19937 random(random_seed+unsigned(1783*pass));
        // Explicit Fisher-Yates keeps the window selection the same across standard libraries.
        for (int i=priority;i<target;++i) {
            const int chosen=i+int(random()%unsigned(int(all.size())-i));
            std::swap(all[i],all[chosen]);
        }
        all.resize(target);
        int improved=0;Seconds saved=0;
        while (!all.empty()) {
            std::vector<bool> used(k,false);
            std::vector<Pair> block,pending;
            for (const auto& p:all) {
                if (used[p.a]||used[p.b]) {pending.push_back(p);continue;}
                used[p.a]=used[p.b]=true;block.push_back(p);
            }
            all.swap(pending);
            std::vector<std::vector<int>> members(k);
            for(int w=0;w<n;++w) members[owner[w]].push_back(w);
            std::vector<Seconds> gains(block.size(),0);
            std::atomic<int> cursor{0};
            auto sequence=[&]{
                for (;;) {
                    const int i=cursor.fetch_add(1,std::memory_order_relaxed);
                    if (i>=int(block.size())) break;
                    const auto& p=block[i];
                    gains[i]=pair_sequence(p.a,p.b,members[p.a],members[p.b],depth,pass,int(random_seed));
                }
            };
            workers.clear();
            for(int t=1;t<std::min(threads,int(block.size()));++t) workers.emplace_back(sequence);
            sequence();for(auto& t:workers)t.join();
            for(Seconds gain:gains) {saved+=gain;improved+=gain>0;}
        }
        return {improved,saved};
    }
    // Remove a few waves from each group in a same-clock region. Enumerate the
    // true route cost for each allowed small subset on top of its retained
    // group core, then solve the resulting disjoint assignment exactly.
    Seconds small_reassignment(const std::vector<int>& region,const std::vector<std::vector<int>>& members,
                               int count_per_group,int trial,unsigned random_seed) {
        std::mt19937 random(random_seed+unsigned(1987*trial));
        std::vector<int> pool,source,quota;
        Seconds before=0;
        for (int g:region) {
            before+=groups[g].cost;
            const auto& all=members[g];
            const int q=std::min(count_per_group,int(all.size()));
            quota.push_back(q);
            struct Rating {double value;int id;};
            std::vector<Rating> potential;
            for (int id:all) {
                const auto& wave=in.waves[id];
                const int rem=groups[g].removal(in,wave);
                int best=std::numeric_limits<int>::max();
                for (int h:region) if (h!=g) best=std::min(best,rem+groups[h].insertion(in,wave));
                const double norm=(trial%4==1||trial%4==3) ? std::sqrt(double(std::max(1,wave.items))) : 1.0;
                const double noise=(trial%7)?double(random()%1600):0.0;
                potential.push_back({(best+noise)/norm,id});
            }
            std::sort(potential.begin(),potential.end(),[](const Rating& a,const Rating& b){
                return std::tie(a.value,a.id)<std::tie(b.value,b.id);
            });
            std::vector<int> selected;
            if (trial%3==1 && groups[g].different_lines>=6) {
                for (const auto& rated:potential) {
                    const int line=in.waves[rated.id].line;
                    if (groups[g].line_counts[line]>q) continue;
                    for(auto id:all) if (in.waves[id].line==line) selected.push_back(id);
                    break;
                }
            }
            for (const auto& rated:potential) {
                if (int(selected.size())>=q) break;
                if (std::find(selected.begin(),selected.end(),rated.id)==selected.end()) selected.push_back(rated.id);
            }
            for (int w:selected) {pool.push_back(w);source.push_back(g);}
        }
        const int n=int(pool.size()),limit=1<<n,full=limit-1;
        require(n>0&&n<=16,"invalid restricted assignment size");
        for (int i=0;i<n;++i) groups[source[i]].update(in,in.waves[pool[i]],false);
        struct Option {int mask;Seconds cost;};
        std::vector<std::vector<Option>> alternatives(region.size());
        for (int j=0;j<int(region.size());++j) {
            const int g=region[j],q=quota[j];
            auto& group=groups[g];
            const int least=std::max(0,q-1),most=std::min(q+1,24-group.wave_count);
            std::function<void(int,int,int)> enumerate=[&](int start,int used,int mask) {
                if (used>=least && group.wave_count>0 && group.item_count>0)
                    alternatives[j].push_back({mask,group.cost});
                if (used>=most) return;
                for (int i=start;i<n;++i) {
                    const int w=pool[i];
                    if (!group.allows_replacement(in,-1,w)) continue;
                    group.update(in,in.waves[w],true);
                    enumerate(i+1,used+1,mask|(1<<i));
                    group.update(in,in.waves[w],false);
                }
            };
            enumerate(0,0,0);
        }
        const Seconds infinity=std::numeric_limits<Seconds>::max()/8;
        std::vector<Seconds> dp(limit,infinity),next(limit,infinity);
        dp[0]=0;
        std::vector<int> reachable{0};
        std::vector<std::vector<int>> choice(region.size(),std::vector<int>(limit,-1));
        for (int j=0;j<int(region.size());++j) {
            std::fill(next.begin(),next.end(),infinity);
            std::vector<int> visited;
            for (int state:reachable) {
                for (const auto& opt:alternatives[j]) {
                    if (state&opt.mask) continue;
                    const int combined=state|opt.mask;
                    if (j+1==int(region.size())&&combined!=full) continue;
                    const Seconds objective=dp[state]+opt.cost;
                    if (objective>=next[combined]) continue;
                    if (next[combined]==infinity) visited.push_back(combined);
                    next[combined]=objective;choice[j][combined]=opt.mask;
                }
            }
            dp.swap(next);reachable.swap(visited);
        }
        require(dp[full]<=before,"original legal allocation missing from restricted search");
        std::vector<int> destination=source;
        if (dp[full]<before) {
            int state=full;
            for (int j=int(region.size())-1;j>=0;--j) {
                const int subset=choice[j][state];
                require(subset>=0,"broken restricted search trace");
                for(int i=0;i<n;++i) if (subset&(1<<i)) destination[i]=region[j];
                state^=subset;
            }
            require(!state,"lost a wave in restricted search");
        }
        for (int i=0;i<n;++i) {
            const int w=pool[i],g=destination[i];
            groups[g].update(in,in.waves[w],true);owner[w]=g;
        }
        Seconds after=0;for(int g:region) after+=groups[g].cost;
        require(after==dp[full],"restricted set costs did not match full group updates");
        return before-after;
    }
    std::pair<int,Seconds> repartition(int pass,int trials,int region_size,int count_per_group,
                                        int threads,unsigned seed_value) {
        const int k=int(groups.size()),n=int(owner.size());
        std::vector<std::vector<int>> original_members(k);
        for(int w=0;w<n;++w) original_members[owner[w]].push_back(w);
        std::vector<std::vector<int>> rank(k,std::vector<int>(k,100000000));
        std::atomic<int> next_group{0};
        auto priorities=[&]{
            for (;;) {
                const int g=next_group.fetch_add(1,std::memory_order_relaxed);if(g>=k)break;
                std::vector<int> removal;
                for (int w:original_members[g]) removal.push_back(groups[g].removal(in,in.waves[w]));
                for (int h=0;h<k;++h) {
                    if (h==g || ends[h]!=ends[g] || !groups[h].wave_count || removal.empty()) continue;
                    std::vector<int> values;
                    for (int i=0;i<int(removal.size());++i)
                        values.push_back(removal[i]+groups[h].insertion(in,in.waves[original_members[g][i]]));
                    const int top=std::min(3,int(values.size()));std::partial_sort(values.begin(),values.begin()+top,values.end());
                    rank[g][h]=std::accumulate(values.begin(),values.begin()+top,0)/top;
                }
            }
        };
        std::vector<std::thread> runners;
        for(int t=1;t<threads;++t) runners.emplace_back(priorities);
        priorities();for(auto& t:runners)t.join();
        std::mt19937 random(seed_value+unsigned(3917*pass));
        std::vector<std::vector<int>> regions;
        for (int t=0;t<trials;++t) {
            const int first=int(random()%unsigned(k));
            if (!active_group(first)||!groups[first].wave_count) continue;
            std::vector<int> region{first};
            while (int(region.size())<region_size) {
                std::vector<std::pair<int,int>> options;
                for(int h=0;h<k;++h) {
                    if (ends[h]!=ends[first] || !groups[h].wave_count ||
                        std::find(region.begin(),region.end(),h)!=region.end()) continue;
                    int value=0;for(int g:region) value+=rank[h][g]+rank[g][h];
                    options.emplace_back(value,h);
                }
                if (options.empty()) break;
                std::sort(options.begin(),options.end());
                const int window=std::min(int(options.size()),(t%4)?7:24);
                const int picked=int(random()%unsigned(window));
                region.push_back(options[picked].second);
            }
            if (region.size()>1)regions.push_back(region);
        }
        int improvements=0;Seconds saved=0;
        while (!regions.empty()) {
            std::vector<bool> occupied(k,false);
            std::vector<std::vector<int>> block,pending;
            for (auto& region:regions) {
                bool overlapping=false;for(int g:region) if(occupied[g])overlapping=true;
                if (overlapping) {pending.push_back(std::move(region));continue;}
                for(int g:region)occupied[g]=true;
                block.push_back(std::move(region));
            }
            regions.swap(pending);
            std::vector<std::vector<int>> members(k);
            for(int w=0;w<n;++w) members[owner[w]].push_back(w);
            const int salt=int(random()%std::uint32_t(100000));
            std::vector<Seconds> gains(block.size());
            std::atomic<int> cursor{0};
            auto process=[&]{
                for (;;) {
                    const int id=cursor.fetch_add(1,std::memory_order_relaxed);
                    if (id>=int(block.size()))break;
                    gains[id]=small_reassignment(block[id],members,count_per_group,salt+id,seed_value);
                }
            };
            runners.clear();for(int t=1;t<std::min(threads,int(block.size()));++t)runners.emplace_back(process);
            process();for(auto& t:runners)t.join();
            for (Seconds gain:gains) {saved+=gain;improvements+=gain>0;}
        }
        return {improvements,saved};
    }
    void perturb(std::mt19937& rng,int changes) {
        const int n=static_cast<int>(owner.size());
        for (int attempt=0,done=0;attempt<changes*120 && done<changes;++attempt) {
            const int a=int(rng()%unsigned(n)),b=int(rng()%unsigned(n)),to=owner[b];
            if (owner[a]!=to && try_move(a,b,to,true)) ++done;
        }
    }
    std::pair<Seconds,int> exact_recompute() const {
        std::vector<std::vector<int>> all(groups.size());
        for (int w=0;w<int(owner.size());++w) {
            const auto& list=in.waves[w].flexible;
            auto& pool=all[owner[w]]; pool.insert(pool.end(),list.begin(),list.end());
        }
        Seconds exact=in.fixed_seconds; int tasks=in.fixed_tasks;
        for (int g=0;g<int(all.size());++g) {
            auto& points=all[g]; std::sort(points.begin(),points.end());
            points.erase(std::unique(points.begin(),points.end()),points.end());
            auto [cost,count]=in.sorted_cost(points);
            require(cost==groups[g].cost,"full sort and incremental group cost disagreed");
            exact+=cost; tasks+=count;
        }
        require(exact==total(),"full plan mismatch");
        return {exact,tasks};
    }
    void save(const fs::path& path) const {
        std::vector<int> ids(groups.size()), order(owner.size());
        int index=0; for (int g=0;g<int(groups.size());++g) if (groups[g].wave_count) ids[g]=++index;
        std::iota(order.begin(),order.end(),0);
        std::sort(order.begin(),order.end(),[&](int a,int b){return in.waves[a].name<in.waves[b].name;});
        std::ofstream f(path,std::ios::binary); require(f.good(),"cannot create plan");
        f<<"wellen_code,group,group_finish_time\n";
        for (int w:order) {
            const int g=owner[w];
            f<<in.waves[w].name<<","<<ids[g]<<","<<format_date(groups[g].finish)<<"\n";
        }
        f.flush(); require(f.good(),"writing plan failed");
    }
};

#include "exchange_cycles.hpp"

static Plan official_hourly(const Input& in) {
    std::vector<int> order(in.waves.size());
    std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](int a,int b){
        return std::tie(in.waves[a].created,in.waves[a].name)<std::tie(in.waves[b].created,in.waves[b].name);
    });
    Plan p; p.assignment.resize(order.size());
    std::vector<int> lines;
    int count=0,items=0;
    for (int id:order) {
        const auto& w=in.waves[id];
        Seconds finish=(w.created+3599)/3600*3600;
        bool new_line=std::find(lines.begin(),lines.end(),w.line)==lines.end();
        if (p.finishes.empty()||p.finishes.back()!=finish||count>=24||items+w.items>85000||(new_line&&lines.size()==7)) {
            p.finishes.push_back(finish); lines.clear(); count=0; items=0; new_line=true;
        }
        if (new_line) lines.push_back(w.line);
        ++count; items+=w.items;
        p.assignment[id]=int(p.finishes.size())-1;
    }
    return p;
}

struct PlanCheck {
    struct Bucket {Seconds fixed=0,variable=0;int tasks=0,groups=0;};
    Seconds seconds=0;
    int tasks=0,groups=0,max_items=0,max_lines=0,max_waves=0;
    Seconds max_wait=0;
    std::map<Seconds,Bucket> buckets;
};

static PlanCheck check_from_wave_lists(const Input& in,const Plan& plan) {
    const int k=static_cast<int>(plan.finishes.size());
    std::vector<std::vector<int>> members(k);
    for (int i=0;i<int(plan.assignment.size());++i) members.at(plan.assignment[i]).push_back(i);
    PlanCheck check; check.seconds=in.fixed_seconds; check.tasks=in.fixed_tasks;
    for (int g=0;g<k;++g) {
        if (members[g].empty()) continue;
        auto& bucket=check.buckets[plan.finishes[g]]; ++bucket.groups;
        std::vector<int> points, countries;
        int qty=0;
        for (int w:members[g]) {
            const auto& wave=in.waves[w];
            bucket.fixed+=wave.fixed_seconds;bucket.tasks+=wave.fixed_tasks;
            const Seconds wait=plan.finishes[g]-wave.created;
            require(wait>=0&&wait<=43200&&plan.finishes[g]%3600==0,"deadline failed");
            check.max_wait=std::max(check.max_wait,wait);
            qty+=wave.items; countries.push_back(wave.line);
            points.insert(points.end(),wave.flexible.begin(),wave.flexible.end());
        }
        std::sort(countries.begin(),countries.end());
        countries.erase(std::unique(countries.begin(),countries.end()),countries.end());
        require(members[g].size()<=24 && qty>=1 && qty<=85000 && countries.size()<=7,"capacity failed");
        check.max_items=std::max(check.max_items,qty);
        check.max_lines=std::max(check.max_lines,int(countries.size()));
        check.max_waves=std::max(check.max_waves,int(members[g].size()));
        ++check.groups;
        std::sort(points.begin(),points.end());
        points.erase(std::unique(points.begin(),points.end()),points.end());
        const auto [seconds,tasks]=in.sorted_cost(points);
        bucket.variable+=seconds;bucket.tasks+=tasks;
        check.seconds+=seconds;check.tasks+=tasks;
    }
    return check;
}

static int score_directory(const fs::path& input,const fs::path& directory,const fs::path& output) {
    const Input in=read_tsv(input);
    auto official=check_from_wave_lists(in,official_hourly(in));
    std::vector<fs::path> paths;
    for (const auto& entry:fs::directory_iterator(directory))
        if (entry.is_regular_file()&&entry.path().extension()==".csv") paths.push_back(entry.path());
    std::sort(paths.begin(),paths.end());
    std::ofstream f(output,std::ios::binary);require(f.good(),"cannot write score table");
    std::ofstream bucket_file(output.string()+".buckets.csv",std::ios::binary);
    require(bucket_file.good(),"cannot write bucket score table");
    bucket_file<<"file,finish,type1_seconds,type2_seconds,all_seconds,tasks,groups\n";
    f<<"file,seconds,tasks,groups,max_items,max_waves,max_lines,max_wait_seconds\n";
    Seconds best=std::numeric_limits<Seconds>::max(); std::string best_name;
    for (const auto& path:paths) {
        auto check=check_from_wave_lists(in,read_plan(path,in));
        const auto name=path.filename().string();
        f<<name<<","<<check.seconds<<","<<check.tasks<<","<<check.groups<<","<<check.max_items<<","<<check.max_waves
         <<","<<check.max_lines<<","<<check.max_wait<<"\n"<<std::flush;
        for(const auto& [finish,b]:check.buckets)
            bucket_file<<name<<","<<format_date(finish)<<","<<b.fixed<<","<<b.variable<<","<<b.fixed+b.variable
                       <<","<<b.tasks<<","<<b.groups<<"\n";
        bucket_file.flush();
        if (check.seconds<best) {
            best=check.seconds;best_name=name;std::cout<<"new seed "<<name<<" "<<best<<std::endl;
        }
    }
    std::cout<<"ranked "<<paths.size()<<" best "<<best_name<<" "<<best<<std::endl;
    return 0;
}

#include "price_columns.hpp"

int main(int argc,char** argv) try {
    if(argc>=2 && std::string_view(argv[1])=="--price")return run_pricing(argc,argv);
    if (argc==5 && std::string_view(argv[1])=="--score-dir")
        return score_directory(argv[2],argv[3],argv[4]);
    if (argc<9) {
        std::cerr<<"Usage: optimize_waves INPUT.tsv SEED.csv OUTPUT_DIR stages sweeps threads random_seed exact_try_limit [wide_neighborhood_0_or_1] [--lock-finish] [--inventory-map sparse.tsv] [--exact-pairs count]\n";
        return 2;
    }
    const int stages=integer(argv[4]),sweeps=integer(argv[5]),threads=integer(argv[6]),limit=integer(argv[8]);
    bool wide=false, lock_finish=false;
    int explicit_pair_limit=0;
    Seconds only_finish=-1;
    bool recombine_only=false;
    int kl_passes=0,kl_budget=120,kl_depth=9;
    int region_passes=0,region_trials=60,region_size=4,region_take=3;
    int cycle_passes=0,cycle_orders=16,cycle_shortlist=48;
    fs::path mapping_file, retention_file, zone_file;
    int option=9;
    if (option<argc && std::string_view(argv[option]).find("--")!=0) wide=integer(argv[option++])!=0;
    for (;option<argc;++option) {
        const std::string_view name(argv[option]);
        if (name=="--lock-finish") lock_finish=true;
        else if (name=="--inventory-map" && option+1<argc) {mapping_file=argv[++option];lock_finish=true;}
        else if (name=="--market-retention" && option+1<argc) {retention_file=argv[++option];lock_finish=true;}
        else if (name=="--forced-zones" && option+1<argc) {zone_file=argv[++option];lock_finish=true;}
        else if (name=="--exact-pairs" && option+1<argc) explicit_pair_limit=integer(argv[++option]);
        else if (name=="--only-finish" && option+1<argc) {only_finish=date_seconds(argv[++option]);lock_finish=true;}
        else if (name=="--kl-only") recombine_only=true;
        else if (name=="--kl-passes" && option+1<argc) kl_passes=integer(argv[++option]);
        else if (name=="--kl-pairs" && option+1<argc) kl_budget=integer(argv[++option]);
        else if (name=="--kl-depth" && option+1<argc) kl_depth=integer(argv[++option]);
        else if (name=="--repartition-passes" && option+1<argc) region_passes=integer(argv[++option]);
        else if (name=="--repartition-trials" && option+1<argc) region_trials=integer(argv[++option]);
        else if (name=="--repartition-groups" && option+1<argc) region_size=integer(argv[++option]);
        else if (name=="--repartition-waves" && option+1<argc) region_take=integer(argv[++option]);
        else if (name=="--cycle-passes" && option+1<argc) cycle_passes=integer(argv[++option]);
        else if (name=="--cycle-orders" && option+1<argc) cycle_orders=integer(argv[++option]);
        else if (name=="--cycle-shortlist" && option+1<argc) cycle_shortlist=integer(argv[++option]);
        else throw std::runtime_error("unknown or incomplete option: "+std::string(name));
    }
    require(stages>0&&sweeps>0&&threads>0&&threads<=32&&limit>0,"invalid search settings");
    std::mt19937 rng(static_cast<unsigned>(integer(argv[7])));
    fs::path out(argv[3]); fs::create_directories(out);
    const auto begin=std::chrono::steady_clock::now();
    InventoryOverlay overlay;
    if (!mapping_file.empty()) overlay.read(mapping_file);
    const bool use_overlay=!mapping_file.empty()||!retention_file.empty()||!zone_file.empty();
    Input in=read_tsv(argv[1],use_overlay?&overlay:nullptr);
    {
        auto reference=official_hourly(in);
        Search check(in,reference);
        auto [seconds,tasks]=check.exact_recompute();
        std::cout<<"hourly "<<seconds<<" tasks "<<tasks<<" groups "<<reference.finishes.size()<<std::endl;
    }
    Plan seed=read_plan(argv[2],in);
    const auto raw_seed=check_from_wave_lists(in,seed);
    std::vector<std::vector<int>> projected_zones;
    if (!zone_file.empty()) {
        require(overlay.entries.empty()&&!retention_file.empty(),"forced zones require the raw identity and point mask");
        projected_zones=forced_zones(zone_file,in,overlay);
    }
    if (use_overlay) overlay.apply(in.waves,seed.assignment,seed.finishes,retention_file);
    if (!zone_file.empty())charge_projected_zones(in,projected_zones);
    Search search(in,seed,lock_finish,only_finish);
    auto [initial,initial_tasks]=search.exact_recompute();
    std::cout<<"seed "<<initial<<" tasks "<<initial_tasks<<" groups "<<seed.finishes.size()<<std::endl;
    if (!mapping_file.empty()) std::cout<<"raw seed "<<raw_seed.seconds<<" mapped rows "<<overlay.entries.size()<<std::endl;
    Seconds best=initial;
    auto best_owner=search.owner;
    std::ofstream ledger(out/"rounds.csv",std::ios::binary);
    ledger<<"stage,sweep,moves,seconds,elapsed_s\n";
    for (int stage=0;stage<stages && !recombine_only;++stage) {
        if (stage) {
            search.restore(best_owner);
            search.perturb(rng,25+12*(stage%5));
        }
        for (int sweep=1;sweep<=sweeps;++sweep) {
            const bool wide_step=wide && (sweep%3!=1 || !mapping_file.empty());
            const int moves=search.descent(threads,limit,wide_step,explicit_pair_limit);
            const Seconds total=search.total();
            const double elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-begin).count();
            ledger<<stage<<","<<sweep<<","<<moves<<","<<total<<","<<elapsed<<"\n"<<std::flush;
            std::cout<<"stage "<<stage<<" sweep "<<sweep<<" moves "<<moves<<" seconds "<<total<<" elapsed "<<elapsed<<std::endl;
            if (total<best) {
                best=total;best_owner=search.owner;
                if (sweep==1||sweep%5==0) {
                    search.exact_recompute();
                    search.save(out/("checkpoint_"+std::to_string(stage)+"_"+std::to_string(sweep)+".csv"));
                }
            }
            if (!moves && (wide_step||!wide)) break;
        }
    }
    search.restore(best_owner);
    if (kl_passes) {
        require(kl_passes>0&&kl_budget>0&&kl_depth>0,"invalid pair recombination settings");
        std::ofstream kl(out/"pair_sequences.csv",std::ios::binary);
        kl<<"pass,pair_budget,improved_pairs,saved_seconds,total_seconds\n";
        for(int pass=0;pass<kl_passes;++pass) {
            const Seconds before=search.total();
            auto [improved,saved]=search.recombine(pass,kl_budget,kl_depth,threads,unsigned(integer(argv[7])));
            require(before-search.total()==saved,"pair sequence total mismatch");
            kl<<pass<<","<<kl_budget<<","<<improved<<","<<saved<<","<<search.total()<<"\n"<<std::flush;
            std::cout<<"pair-sequence "<<pass<<" improved "<<improved<<" saved "<<saved<<" total "<<search.total()<<std::endl;
            search.exact_recompute();search.save(out/("recombined_"+std::to_string(pass)+".csv"));
        }
    }
    if (region_passes) {
        require(region_passes>0&&region_trials>0&&region_size>=2&&region_take>=1&&region_size*region_take<=16,
                "invalid restricted assignment settings");
        std::ofstream log(out/"repartitions.csv",std::ios::binary);
        log<<"pass,trials,improved_regions,saved_seconds,total_seconds\n";
        for(int pass=0;pass<region_passes;++pass) {
            const Seconds before=search.total();
            auto [count,saved]=search.repartition(pass,region_trials,region_size,region_take,threads,unsigned(integer(argv[7])));
            require(before-search.total()==saved,"restricted pass accounting failed");
            log<<pass<<","<<region_trials<<","<<count<<","<<saved<<","<<search.total()<<"\n"<<std::flush;
            std::cout<<"restricted pass "<<pass<<" improved "<<count<<" saved "<<saved<<" total "<<search.total()<<std::endl;
            search.exact_recompute();search.save(out/("reassigned_"+std::to_string(pass)+".csv"));
        }
    }
    if(cycle_passes) {
        require(cycle_passes>0&&cycle_orders>=0&&cycle_shortlist>0,"invalid cycle search settings");
        std::ofstream log(out/"cycles.csv",std::ios::binary);
        log<<"pass,orders,shortlist,applied,saved_seconds,total_seconds\n";
        for(int pass=0;pass<cycle_passes;++pass) {
            const Seconds before=search.total();
            auto [count,saved]=exchange_cycles(search,cycle_orders,cycle_shortlist,threads,unsigned(integer(argv[7])+7919*pass));
            require(before-search.total()==saved,"cycle pass accounting failed");
            search.exact_recompute();search.save(out/("cycles_"+std::to_string(pass)+".csv"));
            log<<pass<<","<<cycle_orders<<","<<cycle_shortlist<<","<<count<<","<<saved<<","<<search.total()<<"\n"<<std::flush;
            if(!count)break;
        }
    }
    auto [verified,tasks]=search.exact_recompute();
    search.save(out/"assignment.csv");
    std::ofstream f(out/"summary.json"); f<<"{\n  \"seed_seconds\": "<<initial<<",\n  \"fixed_seconds\": "<<in.fixed_seconds
     <<",\n  \"seconds\": "<<verified<<",\n  \"tasks\": "<<tasks<<",\n  \"reference_hourly_computed\": true,\n"
     <<"  \"source_rows\": "<<in.rows<<",\n  \"waves\": "<<in.waves.size()
     <<",\n  \"stages\": "<<stages<<",\n  \"sweeps\": "<<sweeps<<",\n  \"random_seed\": "<<argv[7]<<",\n  \"exact_try_limit\": "<<limit
     <<",\n  \"wide_neighborhood\": "<<(wide?"true":"false")<<",\n  \"locked_wave_end_times\": "<<(lock_finish?"true":"false")
     <<",\n  \"sparse_mapping_rows\": "<<overlay.entries.size()<<",\n  \"raw_seed_seconds\": "<<raw_seed.seconds
     <<",\n  \"explicit_pair_limit\": "<<explicit_pair_limit<<",\n  \"pair_sequence_passes\": "<<kl_passes
     <<",\n  \"pair_sequence_budget\": "<<kl_budget<<",\n  \"pair_sequence_depth\": "<<kl_depth
     <<",\n  \"repartition_passes\": "<<region_passes<<",\n  \"repartition_trials\": "<<region_trials
     <<",\n  \"repartition_groups\": "<<region_size<<",\n  \"waves_removed_per_group\": "<<region_take
     <<",\n  \"selected_finish\": \""<<(only_finish<0?"all":format_date(only_finish))<<"\""
     <<",\n  \"cycle_passes\": "<<cycle_passes<<",\n  \"cycle_orders\": "<<cycle_orders<<",\n  \"cycle_shortlist\": "<<cycle_shortlist<<"\n}\n";
    std::cout<<"final "<<verified<<" tasks "<<tasks<<std::endl;
    return 0;
} catch (const std::exception& e) {std::cerr<<"Error: "<<e.what()<<std::endl; return 1;}
