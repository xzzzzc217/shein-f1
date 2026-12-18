// Use the frozen official-geometry implementation without changing its source.
#define main frozen_f1_optimizer_main
#include "optimize_waves.cpp"
#undef main

static Seconds merged_seconds(const Input& input,const Wave& left,const Wave& right) {
    const auto& a=left.flexible;
    const auto& b=right.flexible;
    std::size_t i=0,j=0;
    int previous=-1;
    Seconds seconds=0;
    while(i<a.size() || j<b.size()) {
        int next;
        if(j==b.size() || (i<a.size() && a[i]<b[j])) {
            next=a[i++];
        } else if(i==a.size() || b[j]<a[i]) {
            next=b[j++];
        } else {
            next=a[i++];
            ++j;
        }
        seconds+=input.edge(previous,next);
        previous=next;
    }
    return seconds;
}

int main(int argc,char** argv) try {
    require(argc==4,"usage: pair_savings input.tsv output_directory threads");
    const int threads=integer(argv[3]);
    require(threads>=1&&threads<=8,"threads must be in [1,8]");
    const fs::path out=argv[2];
    fs::create_directories(out);
    const auto started=std::chrono::steady_clock::now();
    const Input input=read_tsv(argv[1]);
    const auto hourly=check_from_wave_lists(input,official_hourly(input));
    const int n=int(input.waves.size());
    std::vector<int> order(n);
    std::iota(order.begin(),order.end(),0);
    std::sort(order.begin(),order.end(),[&](int a,int b){return input.waves[a].name<input.waves[b].name;});
    std::vector<Seconds> solo(n),clock(n);
    std::ofstream names(out/"waves.tsv",std::ios::binary);
    require(names.good(),"cannot write wave index");
    names<<"wellen_code\tfinish\tindividual_type2_seconds\n";
    Seconds variable_total=0;
    for(int i=0;i<n;++i) {
        const auto& wave=input.waves[order[i]];
        solo[i]=input.sorted_cost(wave.flexible).first;
        clock[i]=((wave.created+43199)/43200)*43200;
        require(solo[i]>0,"empty type-2 wave");
        variable_total+=solo[i];
        names<<wave.name<<"\t"<<format_date(clock[i])<<"\t"<<solo[i]<<"\n";
    }
    require(variable_total+input.fixed_seconds==input.single_seconds,"solo sum mismatch");
    names.close();
    std::vector<std::int32_t> saved(std::size_t(n)*n,std::numeric_limits<std::int32_t>::min());
    std::atomic<int> next_row{0};
    auto calculate=[&]{
        for(;;) {
            const int i=next_row.fetch_add(1,std::memory_order_relaxed);
            if(i>=n)break;
            saved[std::size_t(i)*n+i]=std::int32_t(solo[i]);
            for(int j=i+1;j<n;++j) {
                if(clock[i]!=clock[j])continue;
                const auto cost=merged_seconds(input,input.waves[order[i]],input.waves[order[j]]);
                const Seconds improvement=solo[i]+solo[j]-cost;
                if(improvement<std::numeric_limits<std::int32_t>::min()+1LL || improvement>std::numeric_limits<std::int32_t>::max())
                    throw std::runtime_error("pair gain exceeds int32");
                saved[std::size_t(i)*n+j]=saved[std::size_t(j)*n+i]=std::int32_t(improvement);
            }
        }
    };
    std::vector<std::thread> workers;
    for(int t=1;t<threads;++t)workers.emplace_back(calculate);
    calculate();
    for(auto& worker:workers)worker.join();
    std::uint64_t pairs=0,checks=0;
    for(int i=0;i<n;++i)for(int j=i+1;j<n;++j) {
        if(clock[i]!=clock[j])continue;
        ++pairs;
        if(pairs%2017==0||pairs==1) {
            const auto& a=input.waves[order[i]].flexible;
            const auto& b=input.waves[order[j]].flexible;
            std::vector<int> all=a;
            all.insert(all.end(),b.begin(),b.end());
            std::sort(all.begin(),all.end());
            all.erase(std::unique(all.begin(),all.end()),all.end());
            const Seconds cost=input.sorted_cost(all).first;
            require(solo[i]+solo[j]-cost==saved[std::size_t(i)*n+j],"streaming merge differs from full sort");
            ++checks;
        }
    }
    static_assert(std::endian::native==std::endian::little);
    std::ofstream matrix(out/"pair_saved_seconds.i32",std::ios::binary);
    matrix.write(reinterpret_cast<const char*>(saved.data()),std::streamsize(saved.size()*sizeof(saved[0])));
    matrix.close();
    require(matrix.good(),"incomplete pair matrix");
    const auto elapsed=std::chrono::duration<double>(std::chrono::steady_clock::now()-started).count();
    std::ofstream receipt(out/"pair_counts.json");
    receipt<<"{\n  \"waves\": "<<n<<",\n  \"within_clock_pairs\": "<<pairs<<",\n  \"full_sort_crosschecks\": "<<checks
           <<",\n  \"official_single_seconds\": "<<input.single_seconds<<",\n  \"official_hourly_seconds\": "<<hourly.seconds
           <<",\n  \"type2_solo_sum\": "<<variable_total<<",\n  \"elapsed_seconds\": "<<elapsed<<"\n}\n";
    std::cout<<pairs<<" exact same-clock pairs, "<<checks<<" sort cross-checks, "<<elapsed<<" s\n";
    return 0;
} catch(const std::exception& error) {
    std::cerr<<error.what()<<"\n";return 1;
}
