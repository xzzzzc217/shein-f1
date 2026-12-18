// Emit exactly the wave-row retention file from the original official TSV.
#define SHEIN_INVENTORY_EMBEDDED
#include "inventory_swap.cpp"

int main(int argc,char** argv) try {
    if(argc<5) {
        std::cerr<<"project_markets ORIGINAL.tsv WAVES.csv OUTPUT_DIRECTORY PERCENT [PERCENT ...]\n";return 2;
    }
    Schedule plan=read_schedule(argv[2]);Data data=read_data(argv[1],plan);
    auto names=plan.waves.ordered_by_id(), ends=plan.finishes.ordered_by_id(), lexical=ends;
    std::sort(lexical.begin(),lexical.end());
    std::vector<int> clock(ends.size());
    for(int t=0;t<int(ends.size());++t)clock[t]=int(std::lower_bound(lexical.begin(),lexical.end(),ends[t])-lexical.begin());
    auto market=[&](int index) {
        const auto& row=data.stocks[index];
        return std::uint64_t(row.sku)*ends.size()+clock[plan.group_finish[plan.wave_group[row.wave]]];
    };
    std::vector<int> order(data.stocks.size());std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](int a,int b){return std::pair{market(a),a}<std::pair{market(b),b};});
    std::vector<unsigned char> retained_percent(order.size());
    for(int begin=0;begin<int(order.size());) {
        int end=begin+1,first=order[begin];auto key=market(first);
        bool varies_wave=false,varies_place=false;
        while(end<int(order.size()) && market(order[end])==key) {
            const auto& other=data.stocks[order[end++]];
            varies_wave|=other.wave!=data.stocks[first].wave;
            varies_place|=other.location!=data.stocks[first].location;
        }
        std::uint64_t hash=key+157893;
        hash^=hash>>30;hash*=0xbf58476d1ce4e5b9ULL;
        hash^=hash>>27;hash*=0x94d049bb133111ebULL;hash^=hash>>31;
        unsigned char needed=varies_wave&&varies_place?static_cast<unsigned char>(1+hash%100):0;
        for(int j=begin;j<end;++j)retained_percent[order[j]]=needed;
        begin=end;
    }
    std::vector<int> waves(names.size());std::iota(waves.begin(),waves.end(),0);
    std::sort(waves.begin(),waves.end(),[&](int a,int b){return names[a]<names[b];});
    fs::path target(argv[3]);fs::create_directories(target);
    for(int a=4;a<argc;++a) {
        int percent=parse_int(argv[a]);require(percent>=0&&percent<=100,"Invalid market-retention percent");
        std::vector<std::string> masks(names.size());std::size_t retained=0;
        for(int i=0;i<int(data.stocks.size());++i) {
            bool keep=retained_percent[i]<=percent;
            masks[data.stocks[i].wave].push_back(keep?'1':'0');retained+=keep;
        }
        std::ofstream save(target/("retain_"+std::to_string(percent)+".tsv"),std::ios::binary);
        save<<"F1-MARKET-RETENTION-01\n";
        for(int w:waves)save<<names[w]<<'\t'<<masks[w]<<'\n';
        require(save.good(),"Could not persist wave retention file");
        std::cout<<percent<<"% adjustable markets, "<<retained<<"/"<<data.stocks.size()<<" retained demand rows\n";
    }
    return 0;
} catch(const std::exception& ex) {std::cerr<<ex.what()<<'\n';return 1;}
