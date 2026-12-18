// A global relaxation. The chosen schedule and permutation are used only by the witness checks.
#define SHEIN_INVENTORY_EMBEDDED
#include "inventory_swap.cpp"
#include <set>

struct Meta {int goods=0,line=-1,first=0,last=0;};
static int ceil_ratio(int n,int d) {return (n+d-1)/d;}
static int absolute_second(std::string_view date) {
    const int year=parse_int(date.substr(0,4)),month=parse_int(date.substr(5,2)),day=parse_int(date.substr(8,2));
    const auto stamp=std::chrono::sys_days(std::chrono::year{year}/month/day).time_since_epoch().count();
    return int(stamp*86400+parse_int(date.substr(11,2))*3600+parse_int(date.substr(14,2))*60+parse_int(date.substr(17,2)));
}
static std::vector<Meta> metadata(const fs::path& source,Schedule& plan,bool create) {
    std::ifstream in(source,std::ios::binary);std::string row;std::getline(in,row);
    Names lines;std::vector<Meta> meta(plan.wave_group.size());
    std::vector<std::pair<std::string,std::string>> source_attributes(meta.size());
    if(create) {plan.groups.intern("index");plan.finishes.intern("index");plan.group_finish={0};}
    while(std::getline(in,row)) {
        auto f=fields_of(row);
        int w=plan.waves.intern(f[0]);
        if(w==int(meta.size())) {require(create,"unknown wave in schedule");meta.emplace_back();source_attributes.emplace_back();plan.wave_group.push_back(0);}
        auto& m=meta.at(w);
        if(m.line<0) {
            const int t=absolute_second(f[3]);m.first=ceil_ratio(t,3600);m.last=(t+43200)/3600;
            m.line=lines.intern(f[2]);
            source_attributes[w]={std::string(f[2]),std::string(f[3])};
        }
        require(source_attributes[w].first==f[2]&&source_attributes[w].second==f[3],"wave country or creation time varies");
        m.goods+=f[5]=="2";
    }
    for(const auto& m:meta) require(m.line>=0&&m.goods>0,"missing wave attributes");
    return meta;
}

constexpr int WORDS=20;
using Mask=std::array<std::uint64_t,WORDS>;
struct MaskHash {
    size_t operator()(const Mask& m) const {
        std::uint64_t h=0x9e3779b97f4a7c15ULL;
        for(auto x:m) h^=x+0x9e3779b97f4a7c15ULL+(h<<6)+(h>>2);
        return size_t(h);
    }
};
struct WaveCounts {
    int n=0,items=0;
    std::array<int,32> count{},qty{};
    void add(const Meta& m,int d) {n+=d;items+=d*m.goods;count.at(m.line)+=d;qty.at(m.line)+=d*m.goods;}
    int bound(int lines,int wave_limit,int item_limit,int line_limit) const {
        int slots=0;
        for(int l=0;l<lines;++l) slots+=std::max(ceil_ratio(count[l],wave_limit),ceil_ratio(qty[l],item_limit));
        return std::max({ceil_ratio(n,wave_limit),ceil_ratio(items,item_limit),ceil_ratio(slots,line_limit)});
    }
};
struct Packing {
    const std::vector<Meta>& meta;
    std::vector<int> order,rank;
    int lines=0,wave_cap,item_cap,line_cap;
    std::unordered_map<Mask,int,MaskHash> cache;
    explicit Packing(const std::vector<Meta>& m,int max_waves=24,int max_items=85000,int max_lines=7):
        meta(m),order(m.size()),rank(m.size()),wave_cap(max_waves),item_cap(max_items),line_cap(max_lines) {
        require(m.size()<=WORDS*64,"wave mask is too small");
        std::iota(order.begin(),order.end(),0);
        std::sort(order.begin(),order.end(),[&](int a,int b){return std::tie(m[a].first,m[a].last,a)<std::tie(m[b].first,m[b].last,b);});
        for(int i=0;i<int(order.size());++i){rank[order[i]]=i;lines=std::max(lines,meta[i].line+1);
            if(i) require(m[order[i-1]].last<=m[order[i]].last,"creation order is not chronological");}
        require(lines<=32,"country mask is too small");
    }
    int bound(const Mask& mask) {
        auto hit=cache.find(mask);if(hit!=cache.end())return hit->second;
        std::vector<int> list;WaveCounts all;
        for(int k=0;k<WORDS;++k) for(auto bits=mask[k];bits;bits&=bits-1) {
            int w=order[k*64+std::countr_zero(bits)];list.push_back(w);all.add(meta[w],1);
        }
        int result=all.bound(lines,wave_cap,item_cap,line_cap);
        if(list.size()>1) {
            // Groups covering a wave forced to finish at/before h cannot also
            // cover a wave forced to finish strictly after h.
            int low=meta[list.front()].last, high=meta[list.back()].first;
            WaveCounts early,late=all;size_t i=0,j=0;
            for(int h=low;h<high;++h) {
                while(i<list.size()&&meta[list[i]].last<=h) early.add(meta[list[i++]],1);
                while(j<list.size()&&meta[list[j]].first<=h) late.add(meta[list[j++]],-1);
                result=std::max(result,early.bound(lines,wave_cap,item_cap,line_cap)+late.bound(lines,wave_cap,item_cap,line_cap));
            }
        }
        cache.emplace(mask,result);return result;
    }
};

struct Interval {int w,begin,end;}; // Inclusive integer depth or aisle cut.
struct ZoneProof {int z,low,high;}; // Upper bound on minimum, lower bound on maximum route tuple.
struct AisleProof {int key,min_shelf;};
using Axis=std::vector<int>;
struct AisleRanges {int shelf_end=0;std::vector<Interval> left,right,deep;std::vector<int> quantity_depth;};
struct ZoneRanges {Mask entry{};std::vector<Interval> cross,prefix,suffix;int all_goods=0;std::array<int,100> goods_aisle{};};
struct RangeTotals {Integer lower=0,nonempty_features=0,group_units=0;};
static void integrate(std::vector<Interval>& ranges,Packing& packing,RangeTotals& total,int weight,Axis* counts=nullptr) {
    if(ranges.empty())return;
    std::vector<std::pair<int,int>> events;events.reserve(2*ranges.size());
    for(const auto& r:ranges) {require(r.begin<=r.end,"inverted feature interval");
        events.emplace_back(r.begin,packing.rank[r.w]);events.emplace_back(r.end+1,packing.rank[r.w]);}
    std::sort(events.begin(),events.end());
    auto it=events.begin();Mask active{};
    while(it!=events.end()) {
        int d=it->first;
        do {int w=it->second;active[w/64]^=1ULL<<(w%64);++it;}while(it!=events.end()&&it->first==d);
        if(it==events.end())break;
        const int repeat=it->first-d,n=packing.bound(active);
        total.nonempty_features+=n>0?repeat:0;total.group_units+=Integer(n)*repeat;
        total.lower+=Integer(weight)*n*repeat;
        if(counts) {
            if(counts->size()<std::size_t(it->first))counts->resize(it->first);
            for(int k=d;k<it->first;++k)counts->at(k)+=n;
        }
    }
}

struct Span {int lo=std::numeric_limits<int>::max(),hi=-1;void extend(int v){lo=std::min(lo,v);hi=std::max(hi,v);}};
struct ActualGroup {std::unordered_map<int,Span> zone,aisle;};
struct Actual {
    std::vector<ActualGroup> groups;
    std::vector<Integer> zone_charged;
    Integer entry=0,cross=0,left=0,right=0,column=0,irregular=0;
    Integer variable() const {return entry+cross+left+right+column+irregular;}
};
static Actual observed(const Data& data,const Schedule& plan,const std::vector<bool>& regular) {
    Actual actual;actual.groups.resize(plan.group_finish.size());actual.zone_charged.resize(regular.size());std::vector<FixedVisit> visited;
    visited.reserve(data.stocks.size());
    for(const auto& s:data.stocks)visited.push_back({s.assigned_group,s.location});
    const Score check=sorted_score(visited,data.locations);
    std::vector<std::vector<int>> route(actual.groups.size());
    for(const auto& v:visited){auto& xs=route[v.wave];if(xs.empty()||xs.back()!=v.location)xs.push_back(v.location);}
    for(int g=0;g<int(route.size());++g) {
        const auto& pos=route[g];auto& witness=actual.groups[g];
        for(size_t i=0;i<pos.size();) {
            size_t end=i+1;int z=data.locations[pos[i]].zone;
            while(end<pos.size()&&data.locations[pos[end]].zone==z)++end;
            Integer before=actual.entry+actual.cross+actual.left+actual.right;
            actual.entry+=60;auto& zo=witness.zone[z];
            if(!regular[z]) {
                for(size_t t=i+1;t<end;++t)actual.irregular+=distance(data.locations[pos[t-1]],data.locations[pos[t]]);
            } else {
                for(size_t j=i;j<end;) {
                    const auto& start=data.locations[pos[j]];int a=start.aisle;
                    size_t k=j+1;while(k<end&&data.locations[pos[k]].aisle==a)++k;
                    const int s0=start.shelf,s1=data.locations[pos[k-1]].shelf,e=start.aisle_end;
                    zo.extend(a);witness.aisle[z*128+a]={s0,s1};
                    if(j>i)actual.left+=3LL*(e-s0);
                    actual.right+=3LL*(k<end?e-s0:s1-s0);
                    for(size_t t=j+1;t<k;++t)if(data.locations[pos[t-1]].shelf==data.locations[pos[t]].shelf)
                        actual.column+=distance(data.locations[pos[t-1]],data.locations[pos[t]]);
                    j=k;
                }
                actual.cross+=11LL*(zo.hi-zo.lo);
            }
            actual.zone_charged[z]+=actual.entry+actual.cross+actual.left+actual.right-before;i=end;
        }
    }
    require(actual.variable()==check.seconds,"route components failed full original scoring check");
    return actual;
}

struct Certificate {
    std::vector<ZoneRanges> zones;
    std::vector<AisleRanges> aisles;
    RangeTotals cross,left,right;
    Integer entry=0,forced_zone_visits=0,forced_aisle_visits=0,checked_wave_features=0;
    Integer coupled=0;
    int malformed_rows=0,irregular_zones=0,observed_zones=0;
};
static Certificate calculate(const Data& data,const Schedule& plan,const std::vector<Meta>& meta,
                             const std::vector<bool>& regular,const Actual* reference,Packing& pack) {
    Certificate out;out.zones.resize(regular.size());out.aisles.resize(regular.size()*128);
    std::vector<std::vector<ZoneProof>> by_wave_zone(meta.size());
    std::vector<std::vector<AisleProof>> by_wave_aisle(meta.size());
    std::vector<int> stock_order(data.stocks.size());
    std::iota(stock_order.begin(),stock_order.end(),0);
    std::sort(stock_order.begin(),stock_order.end(),[&](int i,int j) {
        const auto& a=data.stocks[i];const auto& b=data.stocks[j];
        return std::tie(a.sku,a.location,a.wave)<std::tie(b.sku,b.location,b.wave);
    });
    std::vector<int> demand(meta.size(),0),owners;
    auto loc=[&](size_t index)->const Location& {return data.locations[data.stocks[stock_order[index]].location];};
    for(size_t begin=0;begin<stock_order.size();) {
        size_t end=begin;const int sku=data.stocks[stock_order[begin]].sku;owners.clear();
        while(end<stock_order.size()&&data.stocks[stock_order[end]].sku==sku) {
            const auto& unit=data.stocks[stock_order[end]];
            if(demand[unit.wave]++==0)owners.push_back(unit.wave);
            const auto& p=data.locations[unit.location];++out.zones[p.zone].all_goods;
            if(p.shelf<0)++out.malformed_rows;
            if(regular[p.zone]) {
                ++out.zones[p.zone].goods_aisle.at(p.aisle);
                auto& axis=out.aisles[p.zone*128+p.aisle];
                auto d=p.aisle_end-p.shelf;require(d>=0,"shelf exceeds physical aisle endpoint");
                if(axis.quantity_depth.size()<=size_t(d))axis.quantity_depth.resize(d+1);
                ++axis.quantity_depth[d];
            }
            ++end;
        }
        for(size_t z0=begin;z0<end;) {
            const int z=loc(z0).zone;size_t z1=z0+1;
            while(z1<end&&loc(z1).zone==z)++z1;
            for(int w:owners) {
                const int outside_allowed=int(end-begin)-demand[w];
                if(int(z1-z0)<=outside_allowed)continue;
                int lo=0,hi=0;
                if(regular[z]) {
                    auto low=loc(z0+outside_allowed),high=loc(z1-1-outside_allowed);
                    lo=low.aisle*128+low.shelf;hi=high.aisle*128+high.shelf;
                }
                by_wave_zone[w].push_back({z,lo,hi});
            }
            if(regular[z]) for(size_t a0=z0;a0<z1;) {
                const auto& p=loc(a0);size_t a1=a0+1;
                while(a1<z1&&loc(a1).aisle==p.aisle)++a1;
                const int key=z*128+p.aisle;out.aisles[key].shelf_end=p.aisle_end;
                for(int w:owners) {
                    const int outside_allowed=int(end-begin)-demand[w];
                    if(int(a1-a0)>outside_allowed)by_wave_aisle[w].push_back({key,loc(a0+outside_allowed).shelf});
                }
                a0=a1;
            }
            z0=z1;
        }
        for(int w:owners)demand[w]=0;
        begin=end;
    }
    std::vector<ZoneProof> zone_info(regular.size());
    for(int w=0;w<int(meta.size());++w) {
        const auto* actual=reference?&reference->groups.at(plan.wave_group.at(w)):nullptr;
        auto& zones=by_wave_zone[w];auto& aisles=by_wave_aisle[w];
        std::sort(zones.begin(),zones.end(),[](const auto& a,const auto& b){return a.z<b.z;});
        for(size_t i=0;i<zones.size();) {
            ZoneProof h=zones[i++];while(i<zones.size()&&zones[i].z==h.z) {
                h.low=std::min(h.low,zones[i].low);h.high=std::max(h.high,zones[i].high);++i;
            }
            zone_info[h.z]=h;auto& target=out.zones[h.z];int t=pack.rank[w];
            target.entry[t/64]|=1ULL<<(t%64);++out.forced_zone_visits;
            if(actual)require(actual->zone.contains(h.z),"guaranteed zone absent in audited assignment");
            if(regular[h.z]&&h.low/128<h.high/128) {
                target.cross.push_back({w,h.low/128,h.high/128-1});
                if(actual){auto s=actual->zone.at(h.z);require(s.lo<=h.low/128&&s.hi>=h.high/128,"forced aisle cut absent");}
            }
            if(regular[h.z]) {
                if(h.low/128<99)target.prefix.push_back({w,h.low/128,98});
                if(h.high/128>0)target.suffix.push_back({w,0,h.high/128-1});
            }
        }
        std::sort(aisles.begin(),aisles.end(),[](const auto&a,const auto&b){return a.key<b.key;});
        for(size_t i=0;i<aisles.size();) {
            AisleProof v=aisles[i++];while(i<aisles.size()&&aisles[i].key==v.key) {
                v.min_shelf=std::min(v.min_shelf,aisles[i++].min_shelf);
            }
            ++out.forced_aisle_visits;
            const int z=v.key/128,a=v.key%128;const auto h=zone_info[z];auto& axis=out.aisles[v.key];
            const int e=axis.shelf_end,deep=e-v.min_shelf;
            axis.deep.push_back({w,0,deep});
            if(actual)require(actual->aisle.contains(v.key)&&actual->aisle.at(v.key).lo<=v.min_shelf,"forced depth absent");
            if(deep>0&&h.low/128<a) {
                axis.left.push_back({w,1,deep});
                if(actual)require(actual->zone.at(z).lo<a,"incoming aisle witness absent");
            }
            const int first=h.high/128>a?1:(h.high/128==a?std::max(1,e-h.high%128+1):deep+1);
            if(first<=deep) {
                axis.right.push_back({w,first,deep});
                if(actual){auto zo=actual->zone.at(z),sh=actual->aisle.at(v.key);
                    require((zo.hi>a||e-sh.hi+1<=first)&&e-sh.lo>=deep,"outgoing or within-aisle witness absent");}
            }
        }
    }
    for(size_t z=0;z<out.zones.size();++z) {
        auto& v=out.zones[z];if(!v.all_goods)continue;
        ++out.observed_zones;if(!regular[z])++out.irregular_zones;
        const int n=std::max(pack.bound(v.entry),ceil_ratio(v.all_goods,pack.item_cap));
        out.entry+=60LL*n;
        if(!regular[z]) {out.coupled+=60LL*n;continue;}
        Axis cuts(100),lo(100),hi(100),incoming,outgoing,all_deep(1);
        RangeTotals ignore;
        integrate(v.cross,pack,out.cross,11,&cuts);integrate(v.prefix,pack,ignore,1,&lo);integrate(v.suffix,pack,ignore,1,&hi);
        int prefix_goods=0;
        for(int c=0;c<99;++c){prefix_goods+=v.goods_aisle[c];
            lo[c]=std::max(lo[c],ceil_ratio(prefix_goods,pack.item_cap));
            hi[c]=std::max(hi[c],ceil_ratio(v.all_goods-prefix_goods,pack.item_cap));}
        for(int a=0;a<100;++a) {
            auto& axis=out.aisles[z*128+a];if(axis.quantity_depth.empty())continue;
            integrate(axis.left,pack,out.left,3,&incoming);integrate(axis.right,pack,out.right,3,&outgoing);
            Axis mandatory(axis.quantity_depth.size());integrate(axis.deep,pack,ignore,1,&mandatory);
            if(all_deep.size()<axis.quantity_depth.size())all_deep.resize(axis.quantity_depth.size());
            int running=0;
            for(int d=int(axis.quantity_depth.size())-1;d>=0;--d) {
                running+=axis.quantity_depth[d];all_deep[d]+=std::max(mandatory[d],ceil_ratio(running,pack.item_cap));
            }
        }
        incoming.resize(all_deep.size());outgoing.resize(all_deep.size());
        auto price=[&](int zone_groups) {
            Integer horizontal=0,vertical=0;
            for(int c=0;c<99;++c)horizontal+=std::max(cuts[c],lo[c]+hi[c]-zone_groups);
            horizontal=std::max<Integer>(horizontal,all_deep[0]-zone_groups);
            for(std::size_t d=1;d<all_deep.size();++d)vertical+=std::max(incoming[d],all_deep[d]-zone_groups)+
                                             std::max(outgoing[d],all_deep[d]-zone_groups);
            return 60LL*zone_groups+11*horizontal+3*vertical;
        };
        const int max_groups=std::min(int(meta.size()),v.all_goods);Integer best=price(n);
        for(int m=n+1;m<=max_groups && 60LL*m<best;++m) best=std::min<Integer>(best,price(m));
        if(reference) {
            int m=0;for(const auto& g:reference->groups)m+=g.zone.contains(int(z));
            require(n<=m && m<=max_groups && best<=price(m) && price(m)<=reference->zone_charged[z],
                    "coupled lower certificate failed at an audited zone");
        }
        out.coupled+=best;
    }
    return out;
}

static int toy(const fs::path& input,const fs::path& output) {
    std::ifstream file(input);int cap,goods,lines,n,rows;
    require(bool(file>>cap>>goods>>lines>>n>>rows),"bad toy header");
    std::vector<Meta> meta(n);for(auto& m:meta)file>>m.first>>m.last>>m.line;
    Data data;std::vector<std::tuple<int,int,int,int,int>> cells;std::vector<bool> reg;
    for(int i=0;i<rows;++i){
        int w,sku,z,a,s,c,e;file>>w>>sku>>z>>a>>s>>c>>e;require(bool(file),"bad toy record");
        if(reg.size()<=size_t(z))reg.resize(z+1,true);
        if(s<0||a<0)reg[z]=false;
        require(s<0||s<=e,"invalid toy shelf");
        cells.emplace_back(z,a,s,c,e);Stock stock;stock.wave=w;stock.sku=sku;
        data.stocks.push_back(stock);++meta.at(w).goods;
    }
    auto positions=cells;std::sort(positions.begin(),positions.end());
    positions.erase(std::unique(positions.begin(),positions.end()),positions.end());
    for(auto [z,a,s,c,e]:positions)data.locations.push_back({z,a,s,c,e});
    for(int i=0;i<rows;++i)data.stocks[i].location=int(std::lower_bound(positions.begin(),positions.end(),cells[i])-positions.begin());
    Packing packing(meta,cap,goods,lines);Schedule unused;
    const auto b=calculate(data,unused,meta,reg,nullptr,packing);
    std::ofstream out(output);out<<b.entry<<" "<<b.cross.lower<<" "<<b.left.lower<<" "<<b.right.lower<<" "<<b.coupled<<"\n";
    return 0;
}

static int certificate_entry(int argc,char** argv)try{
    if(argc==4&&std::string_view(argv[1])=="--toy")return toy(fs::u8path(argv[2]),fs::u8path(argv[3]));
    require(argc==3||argc==5,"usage: global_bound raw.tsv output.json [assignment.csv sparse-inventory.tsv]");
    const bool audit=argc==5;
    Schedule plan=audit?read_schedule(fs::u8path(argv[3])):Schedule{};
    auto meta=metadata(fs::u8path(argv[1]),plan,!audit);
    auto data=read_data(fs::u8path(argv[1]),plan);
    Score fixed=sorted_score(data.fixed,data.locations);std::vector<FixedVisit>().swap(data.fixed);
    std::vector<bool> regular;for(const auto& s:data.stocks) {
        const auto& p=data.locations[s.location];if(int(regular.size())<=p.zone)regular.resize(p.zone+1,true);
        require(p.shelf<0||p.shelf<=p.aisle_end,"negative endpoint contribution requires a separate debit");
        if(p.aisle<0||p.shelf<0)regular[p.zone]=false;
        else require(p.aisle<128&&p.shelf<128,"unsupported regular coordinate");
    }
    std::vector<int> previous(regular.size(),-1);std::vector<bool> stock_place(data.locations.size());
    for(const auto& s:data.stocks)stock_place[s.location]=true;
    for(int i=0;i<int(data.locations.size());++i)if(stock_place[i]){
        const auto& p=data.locations[i];if(!regular[p.zone])continue;
        const int tag=p.aisle*128+p.shelf;
        if(tag<previous[p.zone])regular[p.zone]=false;previous[p.zone]=tag;
    }
    Actual actual;
    if(audit){resume_mapping(data,plan,fs::u8path(argv[4]));actual=observed(data,plan,regular);}
    Packing pack(meta);auto c=calculate(data,plan,meta,regular,audit?&actual:nullptr,pack);
    const Integer independent=c.entry+c.cross.lower+c.left.lower+c.right.lower;
    require(c.coupled>=independent,"joint relaxation weaker than independent components");
    const Integer total=fixed.seconds+c.coupled;
    if(audit)require(c.entry<=actual.entry&&c.cross.lower<=actual.cross&&c.left.lower<=actual.left&&c.right.lower<=actual.right,
                     "lower bound exceeds the real route component");
    std::ofstream file(fs::u8path(argv[2]),std::ios::binary);require(file.good(),"cannot write certificate");
    file<<"{\n  \"bound\": "<<total<<", \"fixed_type1\": "<<fixed.seconds
        <<", \"type2_lower\": "<<c.coupled<<", \"independent_type2_lower\": "<<independent
        <<", \"coupled_improvement\": "<<c.coupled-independent<<",\n  \"lower_components\": {\"entry\": "<<c.entry
        <<", \"lateral\": "<<c.cross.lower<<", \"incoming_depth\": "<<c.left.lower
        <<", \"outgoing_or_within_depth\": "<<c.right.lower<<"},\n  \"zones\": "<<c.observed_zones
        <<", \"irregular_zones\": "<<c.irregular_zones<<", \"unparsed_type2_rows\": "<<c.malformed_rows
        <<", \"distinct_required_sets_within_cache\": "<<pack.cache.size()
        <<", \"mandatory_wave_zone_visits\": "<<c.forced_zone_visits<<", \"mandatory_wave_aisle_visits\": "<<c.forced_aisle_visits
        <<", \"nonempty_required_cuts\": ["<<c.cross.nonempty_features<<","<<c.left.nonempty_features<<","<<c.right.nonempty_features<<"]";
    if(audit)file<<",\n  \"audited_total\": "<<fixed.seconds+actual.variable()<<", \"observed_components\": {\"entry\": "
        <<actual.entry<<", \"lateral\": "<<actual.cross<<", \"incoming_depth\": "<<actual.left
        <<", \"outgoing_or_within_depth\": "<<actual.right<<", \"column\": "<<actual.column
        <<", \"irregular_zone_movement\": "<<actual.irregular<<"}";
    file<<"\n}\n";file.close();require(file.good(),"incomplete bound receipt");
    std::cout<<"global lower "<<total<<" fixed "<<fixed.seconds<<" in "<<c.observed_zones<<" zones"<<std::endl;
    return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<std::endl;return 1;}

#ifdef _WIN32
int wmain(int argc,wchar_t** argv) {
    std::vector<std::string> text;std::vector<char*> args;
    for(int i=0;i<argc;++i){const auto s=fs::path(argv[i]).u8string();text.emplace_back(reinterpret_cast<const char*>(s.data()),s.size());}
    for(auto& s:text)args.push_back(s.data());return certificate_entry(argc,args.data());
}
#else
int main(int argc,char** argv){return certificate_entry(argc,argv);}
#endif
