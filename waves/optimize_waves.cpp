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
#include <iomanip>
#include <iostream>
#include <limits>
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
    void apply(std::vector<Wave>& waves,const std::vector<int>& owner,const std::vector<Seconds>& finish) {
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
        for (int i=0;i<int(waves.size());++i) {
            auto& points=row_locations[i];
            require(int(points.size())==waves[i].items,"inventory demand coverage changed");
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

    int edge(int before,int after) const {
        if (after<0) return 0;
        if (before<0) return 60;
        const auto& a=positions[before];
        const auto& b=positions[after];
        if (a.zone!=b.zone) return 60;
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
    explicit Search(const Input& data,const Plan& seed,bool lock_finish=false):in(data),ends(seed.finishes) {
        if (lock_finish) for (int g:seed.assignment) locked_end.push_back(ends[g]);
        restore(seed.assignment);
    }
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
        return from!=to && permits_clock(a,to) && (b<0 || permits_clock(b,from))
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
            if (touched[from] || touched[to] || from==to || !permits_clock(id,to) ||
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
            if (owner[w]!=g && permits_clock(w,g) && ends[g]>=in.waves[w].created && ends[g]-in.waves[w].created<=43200)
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
                const auto& wave=in.waves[w];
                removal[w]=groups[owner[w]].removal(in,wave);
                for (int g=0;g<k;++g) {
                    if (g==owner[w]||!permits_clock(w,g)||ends[g]<wave.created||ends[g]-wave.created>43200) continue;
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
    Seconds seconds=0;
    int tasks=0,groups=0,max_items=0,max_lines=0,max_waves=0;
    Seconds max_wait=0;
};

static PlanCheck check_from_wave_lists(const Input& in,const Plan& plan) {
    const int k=static_cast<int>(plan.finishes.size());
    std::vector<std::vector<int>> members(k);
    for (int i=0;i<int(plan.assignment.size());++i) members.at(plan.assignment[i]).push_back(i);
    PlanCheck check; check.seconds=in.fixed_seconds; check.tasks=in.fixed_tasks;
    for (int g=0;g<k;++g) {
        if (members[g].empty()) continue;
        std::vector<int> points, countries;
        int qty=0;
        for (int w:members[g]) {
            const auto& wave=in.waves[w];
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
    f<<"file,seconds,tasks,groups,max_items,max_waves,max_lines,max_wait_seconds\n";
    Seconds best=std::numeric_limits<Seconds>::max(); std::string best_name;
    for (const auto& path:paths) {
        auto check=check_from_wave_lists(in,read_plan(path,in));
        const auto name=path.filename().string();
        f<<name<<","<<check.seconds<<","<<check.tasks<<","<<check.groups<<","<<check.max_items<<","<<check.max_waves
         <<","<<check.max_lines<<","<<check.max_wait<<"\n"<<std::flush;
        if (check.seconds<best) {
            best=check.seconds;best_name=name;std::cout<<"new seed "<<name<<" "<<best<<std::endl;
        }
    }
    std::cout<<"ranked "<<paths.size()<<" best "<<best_name<<" "<<best<<std::endl;
    return 0;
}

int main(int argc,char** argv) try {
    if (argc==5 && std::string_view(argv[1])=="--score-dir")
        return score_directory(argv[2],argv[3],argv[4]);
    if (argc<9) {
        std::cerr<<"Usage: optimize_waves INPUT.tsv SEED.csv OUTPUT_DIR stages sweeps threads random_seed exact_try_limit [wide_neighborhood_0_or_1] [--lock-finish] [--inventory-map sparse.tsv] [--exact-pairs count]\n";
        return 2;
    }
    const int stages=integer(argv[4]),sweeps=integer(argv[5]),threads=integer(argv[6]),limit=integer(argv[8]);
    bool wide=false, lock_finish=false;
    int explicit_pair_limit=0;
    fs::path mapping_file;
    int option=9;
    if (option<argc && std::string_view(argv[option]).find("--")!=0) wide=integer(argv[option++])!=0;
    for (;option<argc;++option) {
        const std::string_view name(argv[option]);
        if (name=="--lock-finish") lock_finish=true;
        else if (name=="--inventory-map" && option+1<argc) {mapping_file=argv[++option];lock_finish=true;}
        else if (name=="--exact-pairs" && option+1<argc) explicit_pair_limit=integer(argv[++option]);
        else throw std::runtime_error("unknown or incomplete option: "+std::string(name));
    }
    require(stages>0&&sweeps>0&&threads>0&&threads<=32&&limit>0,"invalid search settings");
    std::mt19937 rng(static_cast<unsigned>(integer(argv[7])));
    fs::path out(argv[3]); fs::create_directories(out);
    const auto begin=std::chrono::steady_clock::now();
    InventoryOverlay overlay;
    if (!mapping_file.empty()) overlay.read(mapping_file);
    Input in=read_tsv(argv[1],mapping_file.empty()?nullptr:&overlay);
    {
        auto reference=official_hourly(in);
        Search check(in,reference);
        auto [seconds,tasks]=check.exact_recompute();
        std::cout<<"hourly "<<seconds<<" tasks "<<tasks<<" groups "<<reference.finishes.size()<<std::endl;
    }
    Plan seed=read_plan(argv[2],in);
    const auto raw_seed=check_from_wave_lists(in,seed);
    if (!mapping_file.empty()) overlay.apply(in.waves,seed.assignment,seed.finishes);
    Search search(in,seed,lock_finish);
    auto [initial,initial_tasks]=search.exact_recompute();
    std::cout<<"seed "<<initial<<" tasks "<<initial_tasks<<" groups "<<seed.finishes.size()<<std::endl;
    if (!mapping_file.empty()) std::cout<<"raw seed "<<raw_seed.seconds<<" mapped rows "<<overlay.entries.size()<<std::endl;
    Seconds best=initial;
    auto best_owner=search.owner;
    std::ofstream ledger(out/"rounds.csv",std::ios::binary);
    ledger<<"stage,sweep,moves,seconds,elapsed_s\n";
    for (int stage=0;stage<stages;++stage) {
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
    auto [verified,tasks]=search.exact_recompute();
    search.save(out/"assignment.csv");
    std::ofstream f(out/"summary.json"); f<<"{\n  \"seed_seconds\": "<<initial<<",\n  \"fixed_seconds\": "<<in.fixed_seconds
     <<",\n  \"seconds\": "<<verified<<",\n  \"tasks\": "<<tasks<<",\n  \"reference_hourly_computed\": true,\n"
     <<"  \"source_rows\": "<<in.rows<<",\n  \"waves\": "<<in.waves.size()
     <<",\n  \"stages\": "<<stages<<",\n  \"sweeps\": "<<sweeps<<",\n  \"random_seed\": "<<argv[7]<<",\n  \"exact_try_limit\": "<<limit
     <<",\n  \"wide_neighborhood\": "<<(wide?"true":"false")<<",\n  \"locked_wave_end_times\": "<<(lock_finish?"true":"false")
     <<",\n  \"sparse_mapping_rows\": "<<overlay.entries.size()<<",\n  \"raw_seed_seconds\": "<<raw_seed.seconds
     <<",\n  \"explicit_pair_limit\": "<<explicit_pair_limit<<"\n}\n";
    std::cout<<"final "<<verified<<" tasks "<<tasks<<std::endl;
    return 0;
} catch (const std::exception& e) {std::cerr<<"Error: "<<e.what()<<std::endl; return 1;}
