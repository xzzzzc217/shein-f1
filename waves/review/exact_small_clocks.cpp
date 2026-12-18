// Exact set partition on the selected small waves, with every other wave's group
// held fixed. Permutations touching selected waves are removed for clock safety.
#define main frozen_wave_main
#include "wave_engine.inc"
#undef main
#include <map>
#include <set>

struct GroupOption {int mask;Seconds cost;};
struct NewGroup {int mask;Seconds finish;};

class SmallClockDP {
    const Input& in;
    const Plan& parent;
    int n,states;
    std::vector<int> wave_id,bit_of;
    std::vector<std::vector<int>> large_members;
    std::vector<Seconds> new_cost,low,high;
    std::vector<int> old_sides,full_groups;
    std::vector<std::vector<GroupOption>> fixed_options;
    Seconds fixed_cost,early,late;
    static constexpr Seconds INF=std::numeric_limits<Seconds>::max()/4;

    void measure_subsets(){
        Group temporary(0,in);int previous=0;
        for(int value=0;value<states;++value){int mask=value^(value>>1);
            if(value){int bit=std::countr_zero(unsigned(mask^previous));temporary.update(in,in.waves[wave_id[bit]],bool(mask&(1<<bit)));}
            if(temporary.item_count<=85000&&temporary.different_lines<=7)new_cost[mask]=temporary.cost;
            previous=mask;}
        low[0]=0;high[0]=INF;
        for(int m=1;m<states;++m){int bit=std::countr_zero(unsigned(m)),rest=m&(m-1),w=wave_id[bit];
            auto created=in.waves[w].created;
            low[m]=std::max(low[rest],(created+3599)/3600*3600);
            high[m]=std::min(high[rest],(created+43200)/3600*3600);
            if(low[m]>high[m])new_cost[m]=INF;
            old_sides[m]=old_sides[rest]|(parent.finishes[parent.assignment[w]]==early?1:2);}
    }

    void build_fixed_options(){
        for(int g=0;g<int(large_members.size());++g){
            const auto& big=large_members[g];if(big.empty())continue;
            Group fixed(parent.finishes[g],in);for(int w:big)fixed.update(in,in.waves[w],true);
            const auto normal=fixed.cost;fixed_cost+=normal;
            if(fixed.wave_count==24)continue;
            std::vector<int> eligible;
            for(int i=0;i<n;++i){auto age=fixed.finish-in.waves[wave_id[i]].created;if(age>=0&&age<=43200)eligible.push_back(i);}
            std::vector<GroupOption> options{{0,0}};
            // Enumerate all feasible subsets directly. A rejected insertion cannot become
            // admissible by adding more waves because all three resource counts only grow.
            auto visit=[&](auto&& self,int start,int mask)->void{
                for(int j=start;j<int(eligible.size());++j){int i=eligible[j],w=wave_id[i];
                    if(!fixed.allows_replacement(in,-1,w))continue;
                    fixed.update(in,in.waves[w],true);int next=mask|(1<<i);
                    options.push_back({next,fixed.cost-normal});self(self,j+1,next);fixed.update(in,in.waves[w],false);
                }};
            visit(visit,0,0);
            if(options.size()>1){full_groups.push_back(g);fixed_options.push_back(std::move(options));}
        }
    }

    void save(const fs::path& path,const Plan& plan)const{
        std::vector<std::tuple<std::string,int,Seconds>> rows;
        for(int w=0;w<int(in.waves.size());++w){int g=plan.assignment[w];rows.emplace_back(in.waves[w].name,g+1,plan.finishes[g]);}
        std::sort(rows.begin(),rows.end());std::ofstream out(path,std::ios::binary);require(out.good(),"cannot save selected clock partition");
        out<<"wellen_code,group,group_finish_time\n";
        for(const auto& [w,g,t]:rows)out<<w<<','<<g<<','<<format_date(t)<<'\n';
    }
public:
    SmallClockDP(const Input& data,const Plan& plan,const std::vector<int>& selected):in(data),parent(plan),
        n(int(selected.size())),states(1<<n),wave_id(selected),bit_of(in.waves.size(),-1),large_members(plan.finishes.size()),
        new_cost(states,INF),low(states),high(states),old_sides(states),fixed_cost(data.fixed_seconds),
        early(*std::min_element(plan.finishes.begin(),plan.finishes.end())),late(*std::max_element(plan.finishes.begin(),plan.finishes.end())){
        require(n>0&&n<=17&&late-early==43200,"expected at most 17 selected waves and two 12-hour anchors");
        for(int i=0;i<n;++i)bit_of[wave_id[i]]=i;
        for(int w=0;w<int(in.waves.size());++w)if(bit_of[w]<0)large_members[parent.assignment[w]].push_back(w);
        measure_subsets();build_fixed_options();
    }

    void solve(bool allow_cross,int preferred,const fs::path& out,std::ofstream& ledger)const{
        // First partition any selected subset into any number of new, admissible groups.
        std::vector<Seconds> free_dp(states,INF);std::vector<int> pick(states,-1),new_count(states,n+1);free_dp[0]=0;new_count[0]=0;
        for(int mask=1;mask<states;++mask){int first=mask&-mask;
            for(int part=mask;part;part=(part-1)&mask){
                if(!(part&first)||new_cost[part]>=INF||(!allow_cross&&old_sides[part]==3))continue;
                Seconds score=new_cost[part]+free_dp[mask^part];
                int count=new_count[mask^part]+1;
                if(std::tie(score,count)<std::tie(free_dp[mask],new_count[mask])){
                    free_dp[mask]=score;new_count[mask]=count;pick[mask]=part;}
            }}
        // Then allocate the remaining selected waves to spare slots of nonempty fixed groups.
        std::vector<Seconds> previous(states,INF),next(states,INF);previous[0]=0;
        std::vector<std::vector<int>> action(fixed_options.size(),std::vector<int>(states,-1));
        for(int j=0;j<int(fixed_options.size());++j){std::fill(next.begin(),next.end(),INF);
            for(int m=0;m<states;++m)if(previous[m]<INF)for(const auto& candidate:fixed_options[j]){
                if(m&candidate.mask)continue;
                int target=m|candidate.mask;Seconds val=previous[m]+candidate.cost;
                if(val<next[target]){next[target]=val;action[j][target]=candidate.mask;}}
            previous.swap(next);
        }
        const int all=states-1;int assigned=-1,best_groups=n+1;Seconds best=INF;
        for(int m=0;m<states;++m){Seconds v=previous[m]+free_dp[all^m];int count=new_count[all^m];
            if(std::tie(v,count)<std::tie(best,best_groups)){best=v;assigned=m;best_groups=count;}}
        require(assigned>=0&&best<INF,"no feasible clock partition");
        Plan result=parent;int remaining=all^assigned;
        for(int j=int(fixed_options.size())-1;j>=0;--j){int part=action[j][assigned];require(part>=0,"missing fixed-group traceback");
            for(int i=0;i<n;++i)if(part&(1<<i))result.assignment[wave_id[i]]=full_groups[j];assigned^=part;}
        int mixed=0,new_groups=0;
        while(remaining){int part=pick[remaining];require(part>0,"missing subset traceback");
            Seconds time=old_sides[part]==1?early:old_sides[part]==2?late:std::clamp(early+(preferred-12)*3600,low[part],high[part]);
            require(time>=low[part]&&time<=high[part],"wrong reconstructed clock");
            int g=int(result.finishes.size());result.finishes.push_back(time);++new_groups;
            if(old_sides[part]==3)++mixed;
            for(int i=0;i<n;++i)if(part&(1<<i))result.assignment[wave_id[i]]=g;
            remaining^=part;}
        const auto full=check_from_wave_lists(in,result);require(full.seconds==fixed_cost+best,"subset optimum failed independent sorted full-route evaluation");
        const std::string file=std::string(allow_cross?"cross_":"fixed_")+std::to_string(n)+"_"+std::to_string(preferred)+".csv";
        save(out/"plans"/file,result);
        ledger<<file<<','<<n<<','<<allow_cross<<','<<preferred<<','<<full.seconds<<','<<full.groups<<','<<mixed<<','<<new_groups<<'\n'<<std::flush;
    }
};

int main(int argc,char** argv)try{
    require(argc>=7,"exact_small_clocks RAW WAVES MAP EXPECTED OUT N [N ...]");
    InventoryOverlay overlay;overlay.read(argv[3]);auto in=read_tsv(argv[1],&overlay);auto plan=read_plan(argv[2],in);
    {
        auto original=in.waves;auto full=overlay;full.apply(in.waves,plan.assignment,plan.finishes);
        require(check_from_wave_lists(in,plan).seconds==std::stoll(argv[4]),"parent stock objective mismatch");in.waves=std::move(original);
    }
    std::vector<int> sorted(in.waves.size());std::iota(sorted.begin(),sorted.end(),0);
    std::sort(sorted.begin(),sorted.end(),[&](int a,int b){return std::tie(in.waves[a].items,in.waves[a].name)<std::tie(in.waves[b].items,in.waves[b].name);});
    std::vector<std::vector<int>> cycles;std::vector<bool> visited(overlay.entries.size());
    for(int i=0;i<int(visited.size());++i)if(!visited[i]){int at=i;std::vector<int> cycle;
        while(!visited[at]){visited[at]=true;cycle.push_back(at);at=overlay.entries[at].to;}require(at==i,"inventory is not a permutation");cycles.push_back(std::move(cycle));}
    fs::path out=argv[5];fs::create_directories(out/"plans");std::ofstream log(out/"choices.csv",std::ios::binary);
    log<<"file,selected_wave_count,allowed_cross_hour,preferred_hour,clipped_inventory_seconds,groups,new_mixed_groups,new_groups\n";
    const auto raw_waves=in.waves;
    for(int arg=6;arg<argc;++arg){int n=integer(argv[arg]);require(n>1&&n<=17,"N must be 2..17");
        std::vector<int> selected(sorted.begin(),sorted.begin()+n);std::vector<bool> active(in.waves.size());
        for(int wave:selected)active[wave]=true;
        auto clipped=overlay;
        for(const auto& cycle:cycles)if(std::any_of(cycle.begin(),cycle.end(),[&](int e){return active[overlay.entries[e].wave];}))
            for(int id:cycle)clipped.entries[id].to=id;
        in.waves=raw_waves;clipped.apply(in.waves,plan.assignment,plan.finishes);
        SmallClockDP solver(in,plan,selected);solver.solve(false,18,out,log);
        for(int hour:std::array<int,3>{14,18,22})solver.solve(true,hour,out,log);
        std::cout<<"exhaustive subset router complete for "<<n<<" waves\n"<<std::flush;
    }
    return 0;
}catch(const std::exception& e){std::cerr<<"ERROR: "<<e.what()<<'\n';return 1;}
