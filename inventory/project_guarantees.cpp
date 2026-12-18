// Necessary per-wave locations, areas and shelves calculated from the unmodified official TSV.
#define SHEIN_INVENTORY_EMBEDDED
#include "inventory_swap.cpp"

int main(int argc,char** argv) try {
    if(argc<4){std::cerr<<"project_guarantees BATCH.tsv WAVES.csv OUT [rack_radius ...]\n";return 2;}
    Schedule plan=read_schedule(argv[2]);Data data=read_data(argv[1],plan);
    std::vector<int> radii;
    for(int i=4;i<argc;++i) {
        int radius=parse_int(argv[i]);
        require(radius>=0&&radius<=99&&radii.size()<12,"Invalid rack radius");
        radii.push_back(radius);
    }
    auto key=[&](int i){
        const auto& s=data.stocks[i];
        return std::pair{plan.group_finish[plan.wave_group[s.wave]],s.sku};
    };
    std::vector<int> order(data.stocks.size());std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](int a,int b){return std::pair{key(a),a}<std::pair{key(b),b};});
    std::vector<std::uint16_t> flags(order.size(),(1u<<(3+radii.size()))-1);
    auto shelf_key=[](const Location& l) {
        return (static_cast<std::uint64_t>(l.zone)*101+l.aisle+1)*101+l.shelf+1;
    };
    for(int a=0;a<int(order.size());) {
        int b=a+1;
        const auto& first=data.stocks[order[a]];
        bool same_wave=true,same_place=true;
        while(b<int(order.size())&&key(order[a])==key(order[b])) {
            const auto& row=data.stocks[order[b++]];
            same_wave&=first.wave==row.wave;same_place&=first.location==row.location;
        }
        if(!same_wave&&!same_place) {
            std::unordered_map<int,int> waves,places,zones;
            std::unordered_map<std::uint64_t,int> shelves;
            for(int j=a;j<b;++j) {
                const auto& s=data.stocks[order[j]];const auto& p=data.locations[s.location];
                ++waves[s.wave];++places[s.location];++zones[p.zone];++shelves[shelf_key(p)];
            }
            for(int j=a;j<b;++j) {
                const auto& s=data.stocks[order[j]];const auto& p=data.locations[s.location];
                int left=b-a-waves.at(s.wave);
                bool cell=places.at(s.location)>left,zone=zones.at(p.zone)>left;
                bool shelf=cell||(p.shelf>=0&&shelves.at(shelf_key(p))>left);
                flags[order[j]]=cell+2*zone+4*shelf;
                for(int d=0;d<int(radii.size());++d) {
                    int within=0;
                    if(p.shelf>=0)for(int u=a;u<b;++u) {
                        const auto& q=data.locations[data.stocks[order[u]].location];
                        within+=q.zone==p.zone&&q.aisle==p.aisle&&q.shelf>=0&&std::abs(q.shelf-p.shelf)<=radii[d];
                    }
                    if(cell||within>left)flags[order[j]]|=1u<<(3+d);
                }
            }
        }
        a=b;
    }
    auto names=plan.waves.ordered_by_id();std::vector<int> waves(names.size());
    std::iota(waves.begin(),waves.end(),0);
    std::sort(waves.begin(),waves.end(),[&](int a,int b){return names[a]<names[b];});
    fs::create_directories(argv[3]);
    std::vector<std::pair<std::string,int>> views{{"forced_cells",1},{"forced_zones",2},{"forced_shelf",4}};
    for(int i=0;i<int(radii.size());++i)views.emplace_back("rack_"+std::to_string(radii[i]),1u<<(3+i));
    for(auto [file,bit]:views) {
        std::vector<std::string> masks(names.size());std::size_t count=0;
        for(int i=0;i<int(data.stocks.size());++i) {
            bool value=(flags[i]&bit)!=0;count+=value;masks[data.stocks[i].wave].push_back(value?'1':'0');
        }
        std::ofstream out(fs::path(argv[3])/(file+".tsv"),std::ios::binary);
        out<<"F1-MARKET-RETENTION-01\n";
        for(int w:waves)out<<names[w]<<'\t'<<masks[w]<<'\n';
        require(out.good(),"Failed to write complete per-wave projection");
        std::cout<<file<<" "<<count<<" of "<<flags.size()<<"\n";
    }
    return 0;
} catch(const std::exception& ex) {std::cerr<<ex.what()<<'\n';return 1;}
