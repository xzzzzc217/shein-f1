// Exact route-subproblem pricing for an external set-partitioning master.
// The dual is for each wave's equality constraint, in type-2 route seconds.
static std::vector<std::string> pricing_fields(const std::string& row,char delimiter) {
    std::vector<std::string> values;std::string part;bool quoted=false;
    for(std::size_t i=0;i<row.size();++i) {
        const char c=row[i];
        if(c=='"') {
            if(quoted&&i+1<row.size()&&row[i+1]=='"') {part.push_back(c);++i;}
            else quoted=!quoted;
        } else if(c==delimiter&&!quoted) {values.push_back(part);part.clear();}
        else if(c!='\r')part.push_back(c);
    }
    require(!quoted,"unclosed CSV field in pricing input");
    values.push_back(part);return values;
}

static Seconds pricing_clock(std::string value,Seconds created,Seconds first_day) {
    if(!value.empty()&&value.back()=='Z')value.pop_back();
    if(value.size()>=19 && (value[4]=='-'&&value[7]=='-'))return date_seconds(value);
    if(value.size()==16 && value[4]=='-')return date_seconds(value+":00");
    const double number=std::stod(value);
    const Seconds h=static_cast<Seconds>(std::llround(number));
    require(std::abs(double(h)-number)<1e-7,"nonintegral finish hour");
    if(h>1000000000)return h;
    if(h>100000)return h*3600;
    require(h>=0&&h<=1000,"bad finish hour");
    Seconds t=first_day+h*3600;
    if(h==0 && t<created)t+=86400;
    return t;
}

struct PricedGroup {
    Seconds finish=0,cost=0;
    double surplus=0;
    std::vector<int> members;
};

struct PricePool {
    Seconds finish;
    std::vector<int> eligible;
    std::vector<double> dual;
    std::vector<double> guide;
    std::vector<std::vector<int>> anchors;
    explicit PricePool(Seconds stamp,std::size_t waves):finish(stamp),dual(waves,std::numeric_limits<double>::quiet_NaN()){}
};

struct PricingWalk {
    const Input& in;
    const PricePool& pool;
    Group group;
    std::vector<int> chosen;
    std::vector<bool> inside;
    double dual_sum=0;
    std::map<std::vector<int>,PricedGroup> found;
    double retention_floor=0;
    const std::vector<int>* target=nullptr;
    std::string phase="anchor",hit;
    std::vector<std::string> actions;
    explicit PricingWalk(const Input& source,const PricePool& p,const std::vector<int>* wanted=nullptr):
        in(source),pool(p),group(p.finish,source),inside(source.waves.size(),false),target(wanted){}
    void change(int w,bool add) {
        require(inside[w]!=add,"duplicate pricing mutation");
        group.update(in,in.waves[w],add);inside[w]=add;
        if(add) {chosen.push_back(w);dual_sum+=pool.dual[w];}
        else {chosen.erase(std::find(chosen.begin(),chosen.end(),w));dual_sum-=pool.dual[w];}
        if(target) {
            std::ostringstream row;row<<phase<<"\t"<<(add?"add":"remove")<<"\t"<<in.waves[w].name
               <<"\t"<<group.cost<<"\t"<<std::setprecision(16)<<dual_sum;
            actions.push_back(row.str());
        }
    }
    void remember(int out=-1,int enter=-1,Seconds delta=0) {
        const double value=dual_sum+(enter>=0?pool.dual[enter]:0)-(out>=0?pool.dual[out]:0)-(group.cost+delta);
        if(value<=std::max(1e-5,retention_floor))return;
        std::vector<int> candidate=chosen;
        if(out>=0)candidate.erase(std::find(candidate.begin(),candidate.end(),out));
        if(enter>=0)candidate.push_back(enter);
        if(candidate.empty())return;
        std::sort(candidate.begin(),candidate.end());
        if(target && hit.empty() && candidate==*target) {
            std::ostringstream proof;
            proof<<"phase\taction\twave\tseconds_after\ttrue_dual_after\n";
            for(const auto& action:actions)proof<<action<<"\n";
            proof<<"selected_neighbor\tout\t"<<(out<0?"":in.waves[out].name)<<"\t\t\n";
            proof<<"selected_neighbor\tin\t"<<(enter<0?"":in.waves[enter].name)<<"\t"<<group.cost+delta
                 <<"\t"<<std::setprecision(16)<<value+group.cost+delta<<"\n";
            hit=proof.str();
        }
        found.try_emplace(candidate,PricedGroup{pool.finish,group.cost+delta,value,candidate});
        if(found.size()>=700) {
            std::vector<double> scores;scores.reserve(found.size());
            for(const auto& [key,item]:found)scores.push_back(item.surplus);
            std::nth_element(scores.begin(),scores.begin()+350,scores.end(),std::greater<double>());
            retention_floor=scores[350];
            for(auto it=found.begin();it!=found.end();) {
                if(it->second.surplus<retention_floor)it=found.erase(it);else ++it;
            }
        }
    }
    void reset(const std::vector<int>& members) {
        while(!chosen.empty())change(chosen.back(),false);
        require(!group.cost,"pricing group reset failed");
        for(int w:members) {
            require(std::isfinite(pool.dual[w])&&group.allows_replacement(in,-1,w),"invalid pricing anchor");
            change(w,true);
        }
        remember();
    }
    void greedily_fill(int style,std::mt19937& rng) {
        phase="fill";
        while(group.wave_count<24) {
            struct Choice {double priority;int id;int delta;};
            std::vector<Choice> options;
            for(int w:pool.eligible) {
                if(inside[w]||!group.allows_replacement(in,-1,w))continue;
                const int delta=group.insertion(in,in.waves[w]);
                const double reward=pool.guide[w]-delta;
                const double normal=style%3==1?std::sqrt(1.0+in.waves[w].items/1400.0):1.0;
                const double line_cost=style%3==2&&group.line_counts[in.waves[w].line]==0?750.0:0;
                options.push_back({(reward-line_cost)/normal,w,delta});
            }
            if(options.empty())break;
            const int count=std::min(5,int(options.size()));
            std::partial_sort(options.begin(),options.begin()+count,options.end(),[](const Choice& a,const Choice& b){
                return std::tie(a.priority,a.id)>std::tie(b.priority,b.id);
            });
            for(int i=0;i<count;++i)remember(-1,options[i].id,options[i].delta);
            const int slot=(style>=3&&rng()%5==0)?int(rng()%unsigned(std::min(3,count))):0;
            change(options[slot].id,true);remember();
        }
    }
    void ascent(int steps,int exact_swaps) {
        phase="ascent";
        for(int round=0;round<steps;++round) {
            struct Move {double gain;int out,in;int change;};
            Move best{1e-6,-1,-1,0};
            std::vector<std::pair<int,int>> removal,addition;
            for(int w:chosen) {
                const int delta=group.removal(in,in.waves[w]);removal.emplace_back(w,delta);
                if(chosen.size()>1) {
                    const double gain=-pool.guide[w]-delta;
                    remember(w,-1,delta);
                    if(gain>best.gain)best={gain,w,-1,delta};
                }
            }
            for(int w:pool.eligible)if(!inside[w]) {
                const int delta=group.insertion(in,in.waves[w]);addition.emplace_back(w,delta);
                if(group.allows_replacement(in,-1,w)) {
                    const double gain=pool.guide[w]-delta;
                    remember(-1,w,delta);
                    if(gain>best.gain)best={gain,-1,w,delta};
                }
            }
            std::vector<Move> swaps;
            for(auto [leave,sub]:removal)for(auto [arrive,add]:addition) {
                if(!group.allows_replacement(in,leave,arrive))continue;
                const double estimate=pool.guide[arrive]-pool.guide[leave]-sub-add;
                swaps.push_back({estimate,leave,arrive,0});
            }
            const int keep=std::min(exact_swaps,int(swaps.size()));
            std::partial_sort(swaps.begin(),swaps.begin()+keep,swaps.end(),[](const Move& a,const Move& b){
                return std::tie(a.gain,a.out,a.in)>std::tie(b.gain,b.out,b.in);
            });
            for(int i=0;i<keep;++i) {
                auto& m=swaps[i];
                m.change=group.replacement(in,in.waves[m.out],in.waves[m.in]);
                m.gain=pool.guide[m.in]-pool.guide[m.out]-m.change;
                remember(m.out,m.in,m.change);
                if(m.gain>best.gain)best=m;
            }
            if(best.out<0&&best.in<0)break;
            const Seconds before=group.cost;
            if(best.out>=0)change(best.out,false);
            if(best.in>=0)change(best.in,true);
            require(group.cost-before==best.change,"pricing route delta mismatch");
            remember();
        }
    }
};

static int run_pricing(int argc,char** argv) {
    require(argc>=6,"--price INPUT.tsv DUAL.csv PLAN_PATHS.txt OUTPUT.tsv [--tight active.tsv] [--anchors N] [--restarts N] [--steps N] [--threads N] [--limit N]");
    int anchors_per_clock=60,restarts=2,steps=4,threads=3,output_limit=5000,swaps=48,solo_starts=18;
    fs::path active,inventory_path,anchor_path,guide_plan,excluded_file,trace_path;
    Seconds expected_anchor=-1;
    double stabilization=0;
    for(int i=6;i<argc;++i) {
        const std::string name=argv[i];require(i+1<argc,"pricing option missing value");
        if(name=="--tight")active=argv[++i];
        else if(name=="--inventory-map")inventory_path=argv[++i];
        else if(name=="--clock-anchor")anchor_path=argv[++i];
        else if(name=="--expect-anchor")expected_anchor=std::stoll(argv[++i]);
        else if(name=="--guide-plan")guide_plan=argv[++i];
        else if(name=="--exclude-waves")excluded_file=argv[++i];
        else if(name=="--trace-target")trace_path=argv[++i];
        else if(name=="--stabilize")stabilization=std::stod(argv[++i]);
        else if(name=="--anchors")anchors_per_clock=integer(argv[++i]);
        else if(name=="--restarts")restarts=integer(argv[++i]);
        else if(name=="--steps")steps=integer(argv[++i]);
        else if(name=="--threads")threads=integer(argv[++i]);
        else if(name=="--limit")output_limit=integer(argv[++i]);
        else if(name=="--swaps")swaps=integer(argv[++i]);
        else if(name=="--solo")solo_starts=integer(argv[++i]);
        else throw std::runtime_error("unknown price option "+name);
    }
    require(anchors_per_clock>0&&restarts>=0&&steps>0&&threads>=1&&threads<=8&&swaps>0&&output_limit>0,"invalid pricing budget");
    require(inventory_path.empty()==anchor_path.empty(),"mapped pricing requires both inventory map and clock anchor");
    InventoryOverlay overlay;
    if(!inventory_path.empty())overlay.read(inventory_path);
    Input in=read_tsv(argv[2],inventory_path.empty()?nullptr:&overlay);const int n=int(in.waves.size());
    const auto reference=check_from_wave_lists(in,official_hourly(in));
    std::vector<Seconds> locked_clock;
    if(!inventory_path.empty()) {
        const auto anchor=read_plan(anchor_path,in);
        const auto raw=check_from_wave_lists(in,anchor);
        overlay.apply(in.waves,anchor.assignment,anchor.finishes);
        for(int g:anchor.assignment)locked_clock.push_back(anchor.finishes[g]);
        const auto mapped=check_from_wave_lists(in,anchor);
        require(expected_anchor<0||mapped.seconds==expected_anchor,"mapped pricing anchor mismatch");
        std::cout<<"mapped pricing raw anchor "<<raw.seconds<<" mapped anchor "<<mapped.seconds
                 <<" mapped records "<<overlay.entries.size()<<std::endl;
    }
    Seconds day=in.waves.front().created;
    for(const auto& w:in.waves)day=std::min(day,w.created);
    day=day/86400*86400;
    std::map<Seconds,PricePool> pools;
    std::ifstream dual(argv[3]);require(dual.good(),"cannot read wave duals");
    std::string line;std::getline(dual,line);if(line.starts_with("\xef\xbb\xbf"))line.erase(0,3);
    const char delim=line.find('\t')!=line.npos?'\t':',';
    const auto headers=pricing_fields(line,delim);
    auto column=[&](std::string_view key) {
        auto it=std::find(headers.begin(),headers.end(),key);require(it!=headers.end(),"missing pricing field "+std::string(key));
        return int(it-headers.begin());
    };
    const int wi=column("wellen_code"),hi=column("finish_hour"),di=column("dual_seconds");
    std::vector<bool> seen(n,false);
    while(std::getline(dual,line)) {
        if(line.empty()||line=="\r")continue;
        const auto f=pricing_fields(line,delim);
        require(f.size()==headers.size(),"short pricing row");
        auto it=in.wave_ids.ids.find(f[wi]);require(it!=in.wave_ids.ids.end(),"unknown wave in duals");
        const int w=it->second;const Seconds time=pricing_clock(f[hi],in.waves[w].created,day);
        require(time%3600==0&&time>=in.waves[w].created&&time-in.waves[w].created<=43200,"dual for ineligible finish");
        require(locked_clock.empty()||time==locked_clock[w],"dual crosses the fixed inventory reference clock");
        auto& pool=pools.try_emplace(time,time,n).first->second;
        require(!std::isfinite(pool.dual[w]),"duplicate wave/clock dual");
        pool.dual[w]=std::stod(f[di]);require(std::isfinite(pool.dual[w]),"nonfinite dual");
        pool.eligible.push_back(w);seen[w]=true;
    }
    require(std::count(seen.begin(),seen.end(),true)==n,"dual file is incomplete; require all official waves");
    std::vector<bool> excluded(n,false);
    if(!excluded_file.empty()) {
        std::ifstream banned(excluded_file);require(banned.good(),"cannot read excluded-wave list");
        while(std::getline(banned,line)) {
            if(!line.empty()&&line.back()=='\r')line.pop_back();
            if(line.empty()||line[0]=='#'||line=="wellen_code")continue;
            auto id=in.wave_ids.ids.find(line);require(id!=in.wave_ids.ids.end(),"unknown diversification wave");
            excluded[id->second]=true;
        }
        for(auto& [finish,pool]:pools) {
            std::erase_if(pool.eligible,[&](int w){return excluded[w];});
        }
    }
    std::vector<double> solo(n);for(int w=0;w<n;++w)solo[w]=in.sorted_cost(in.waves[w].flexible).first;
    require(stabilization>=0&&stabilization<=1,"pricing guide weight must be in [0,1]");
    for(auto& [finish,pool]:pools)pool.guide=pool.dual;
    if(stabilization>0) {
        if(guide_plan.empty())guide_plan=anchor_path;
        require(!guide_plan.empty(),"a guide plan is required for pricing stabilization");
        const auto plan=read_plan(guide_plan,in);std::vector<std::vector<int>> members(plan.finishes.size());
        for(int w=0;w<n;++w)members[plan.assignment[w]].push_back(w);
        for(int g=0;g<int(members.size());++g) {
            const auto finish=plan.finishes[g];auto it=pools.find(finish);if(it==pools.end())continue;
            auto& pool=it->second;Group group(finish,in);double weight_sum=0;
            for(int w:members[g]) {
                require(std::isfinite(pool.dual[w])&&group.allows_replacement(in,-1,w),
                        "guide plan did not preserve legal dual scope");
                group.update(in,in.waves[w],true);weight_sum+=std::max(1.0,solo[w]);
            }
            std::vector<double> marginal;double sum=0;
            for(int w:members[g]) {
                const double value=std::max(0,-group.removal(in,in.waves[w]));
                marginal.push_back(value);sum+=value;
            }
            for(int i=0;i<int(members[g].size());++i) {
                const int w=members[g][i];
                const double reference=sum>group.cost?group.cost*marginal[i]/sum:
                    marginal[i]+(group.cost-sum)*std::max(1.0,solo[w])/weight_sum;
                pool.guide[w]=(1-stabilization)*pool.dual[w]+stabilization*reference;
            }
        }
        std::cout<<"column search guidance anchored at weight "<<stabilization<<"; true duals retained for output"<<std::endl;
    }
    std::map<Seconds,std::map<std::vector<int>,double>> anchor_values;
    auto register_group=[&](Seconds finish,std::vector<int> group) {
        if(!excluded_file.empty())std::erase_if(group,[&](int w){return excluded[w];});
        auto pit=pools.find(finish);if(pit==pools.end()||group.empty()||group.size()>24)return;
        auto& pool=pit->second;std::sort(group.begin(),group.end());
        if(std::adjacent_find(group.begin(),group.end())!=group.end())return;
        if(anchor_values[finish].contains(group))return;
        std::vector<int> points,countries;double dual_sum=0;int qty=0;
        for(int w:group) {
            if(!std::isfinite(pool.dual[w]))return;
            const auto& wave=in.waves[w];qty+=wave.items;countries.push_back(wave.line);dual_sum+=pool.dual[w];
            points.insert(points.end(),wave.flexible.begin(),wave.flexible.end());
        }
        std::sort(countries.begin(),countries.end());countries.erase(std::unique(countries.begin(),countries.end()),countries.end());
        if(qty<=0||qty>85000||countries.size()>7)return;
        std::sort(points.begin(),points.end());points.erase(std::unique(points.begin(),points.end()),points.end());
        anchor_values[finish].emplace(std::move(group),dual_sum-in.sorted_cost(points).first);
    };
    std::ifstream seed_files(argv[4]);require(seed_files.good(),"cannot read seed path list");
    while(std::getline(seed_files,line)) {
        if(!line.empty()&&line.back()=='\r')line.pop_back();if(line.empty()||line[0]=='#')continue;
        auto plan=read_plan(fs::u8path(line),in);
        std::vector<std::vector<int>> clusters(plan.finishes.size());
        for(int w=0;w<n;++w)clusters[plan.assignment[w]].push_back(w);
        for(int g=0;g<int(clusters.size());++g)register_group(plan.finishes[g],std::move(clusters[g]));
    }
    if(!active.empty()) {
        std::ifstream tight(active);require(tight.good(),"cannot read active priced columns");std::getline(tight,line);
        if(line.starts_with("\xef\xbb\xbf"))line.erase(0,3);
        const auto fields=pricing_fields(line,'\t');
        auto ti=std::find(fields.begin(),fields.end(),"finish_hour"),ids=std::find(fields.begin(),fields.end(),"wellen_codes");
        if(ids==fields.end())ids=std::find(fields.begin(),fields.end(),"waves");
        require(ti!=fields.end()&&ids!=fields.end(),"active TSV needs finish_hour and waves or wellen_codes");
        while(std::getline(tight,line)) {
            if(line.empty()||line=="\r")continue;auto f=pricing_fields(line,'\t');require(f.size()==fields.size(),"short active TSV");
            std::string members=f[ids-fields.begin()];std::replace(members.begin(),members.end(),'|',',');
            std::vector<int> group;for(const auto& s:pricing_fields(members,',')) {
                auto pos=in.wave_ids.ids.find(s);require(pos!=in.wave_ids.ids.end(),"unknown active-column wave");group.push_back(pos->second);
            }
            if(!group.empty()) {
                const auto finish=pricing_clock(f[ti-fields.begin()],in.waves[group.front()].created,day);
                register_group(finish,std::move(group));
            }
        }
    }
    struct Job {PricePool* pool;std::vector<int> core;unsigned seed;int style;};
    std::vector<Job> jobs;
    for(auto& [finish,pool]:pools) {
        if(pool.eligible.empty())continue;
        std::sort(pool.eligible.begin(),pool.eligible.end());
        std::vector<std::pair<double,std::vector<int>>> ranking;
        for(const auto& [group,value]:anchor_values[finish])ranking.emplace_back(-value,group);
        std::sort(ranking.begin(),ranking.end());
        std::vector<int> covered(n);
        std::vector<bool> chosen(ranking.size(),false);
        for(int a=0;a<std::min(anchors_per_clock,int(ranking.size()));++a) {
            int best=-1;double value=-std::numeric_limits<double>::infinity();
            for(int j=0;j<int(ranking.size());++j)if(!chosen[j]) {
                double rarity=0;for(int w:ranking[j].second)rarity+=1.0/(1.0+covered[w]);
                const double candidate=-ranking[j].first+(a%3?500:0)*rarity;
                if(candidate>value){value=candidate;best=j;}
            }
            chosen[best]=true;const auto& members=ranking[best].second;
            for(int w:members)++covered[w];
            jobs.push_back({&pool,members,unsigned(93199+a*977),0});
            for(int r=0;r<restarts;++r)jobs.push_back({&pool,members,unsigned(9173+a*337+r*31469),1+r});
        }
        std::vector<int> starter=pool.eligible;
        std::sort(starter.begin(),starter.end(),[&](int a,int b){
            return std::pair{pool.dual[a]-solo[a],-a}>std::pair{pool.dual[b]-solo[b],-b};
        });
        std::mt19937 random(17731);
        const int starts=std::min(int(starter.size()),std::max(0,solo_starts));
        for(int i=0;i<starts;++i) {
            const int w=i<starts/2?starter[i]:starter[random()%starter.size()];
            jobs.push_back({&pool,{w},unsigned(7411+i*997),5+i%3});
        }
        std::cout<<"price clock "<<format_date(finish)<<" waves "<<pool.eligible.size()
                 <<" distinct seed groups "<<ranking.size()<<std::endl;
    }
    std::vector<int> trace_members;Seconds trace_clock=0;
    if(!trace_path.empty()) {
        std::ifstream trace(trace_path);require(trace.good(),"cannot read target column");
        require(bool(std::getline(trace,line)),"empty target definition");
        auto fields=pricing_fields(line,'\t');require(fields.size()==2,"target must be one headerless finish_hour TAB comma-wave-list row");
        for(const auto& name:pricing_fields(fields[1],',')) {
            auto it=in.wave_ids.ids.find(name);require(it!=in.wave_ids.ids.end(),"unknown target wave");trace_members.push_back(it->second);
        }
        require(!trace_members.empty(),"empty target wave set");
        trace_clock=pricing_clock(fields[0],in.waves[trace_members.front()].created,day);
        std::sort(trace_members.begin(),trace_members.end());
    }
    std::vector<std::string> traces(jobs.size());
    std::atomic<int> next{0},done{0};
    std::vector<std::map<std::vector<int>,PricedGroup>> outcomes(jobs.size());
    auto search=[&]{
        for(;;) {
            const int index=next.fetch_add(1,std::memory_order_relaxed);if(index>=int(jobs.size()))break;
            auto& work=jobs[index];
            const bool tracking=!trace_members.empty()&&trace_clock==work.pool->finish;
            PricingWalk walk(in,*work.pool,tracking?&trace_members:nullptr);std::mt19937 rng(work.seed);
            walk.reset(work.core);
            if(work.style>0) {
                walk.phase="destroy";
                if(walk.chosen.size()>2) {
                    const int count=std::min(int(walk.chosen.size())-1,2+int(rng()%6));
                    if(work.style%3==1) {
                        for(int i=0;i<count;++i)walk.change(walk.chosen[rng()%walk.chosen.size()],false);
                    } else {
                        for(int i=0;i<count;++i) {
                            int target=-1;double score=std::numeric_limits<double>::infinity();
                            for(int w:walk.chosen) {
                                double retention=work.pool->guide[w]+walk.group.removal(in,in.waves[w]);
                                if(retention<score){score=retention;target=w;}
                            }
                            walk.change(target,false);
                        }
                    }
                }
                walk.greedily_fill(work.style,rng);
            }
            walk.ascent(steps,swaps);
            if(tracking && walk.found.contains(trace_members) && !walk.hit.empty()) {
                std::ostringstream proof;
                proof<<"job\t"<<index<<"\nclock\t"<<format_date(work.pool->finish)<<"\nstyle\t"<<work.style
                     <<"\nrandom_seed\t"<<work.seed<<"\nsteps\t"<<steps<<"\nexact_swap_shortlist\t"<<swaps
                     <<"\ncore_waves\t";
                for(int j=0;j<int(work.core.size());++j){if(j)proof<<',';proof<<in.waves[work.core[j]].name;}
                proof<<"\n"<<walk.hit;traces[index]=proof.str();
            }
            outcomes[index]=std::move(walk.found);
            const int finished=++done;
            if(finished%40==0||finished==int(jobs.size()))
                std::cout<<"priced starts "<<finished<<"/"<<jobs.size()<<std::endl;
        }
    };
    std::vector<std::thread> workers;
    for(int t=1;t<threads;++t)workers.emplace_back(search);search();for(auto& worker:workers)worker.join();
    std::map<std::pair<Seconds,std::vector<int>>,PricedGroup> columns;
    for(auto& result:outcomes)for(auto& [members,group]:result)
        columns.try_emplace(std::pair{group.finish,members},std::move(group));
    outcomes.clear();
    std::vector<const PricedGroup*> ordered;
    for(auto& [key,group]:columns)ordered.push_back(&group);
    std::sort(ordered.begin(),ordered.end(),[](const auto* a,const auto* b){
        if(a->surplus!=b->surplus)return a->surplus>b->surplus;
        return std::tie(a->finish,a->members)<std::tie(b->finish,b->members);
    });
    std::vector<const PricedGroup*> emitted;
    std::vector<int> membership(n);std::vector<bool> take(ordered.size());
    const int elite=std::min(int(ordered.size()),std::max(1,output_limit/3));
    for(int pass=0;pass<3;++pass)for(int i=0;i<int(ordered.size())&&int(emitted.size())<output_limit;++i) {
        if(take[i])continue;
        const auto& group=*ordered[i];
        const bool rare=std::any_of(group.members.begin(),group.members.end(),[&](int w){return membership[w]<5;});
        if((pass==0&&i>=elite)||(pass==1&&!rare))continue;
        take[i]=true;emitted.push_back(&group);for(int w:group.members)++membership[w];
    }
    const fs::path out=argv[5];if(out.has_parent_path())fs::create_directories(out.parent_path());
    std::ofstream table(out,std::ios::binary);require(table.good(),"cannot write priced TSV");
    table<<"finish_hour\ttype2_seconds\tdual_sum\tpricing_surplus\twave_count\ttype2_items\tcountry_lines\twaves\n"<<std::setprecision(16);
    for(const auto* p:emitted) {
        std::vector<int> points,countries;std::vector<std::string> names;int qty=0;double value=0;
        for(int w:p->members) {
            const auto& wave=in.waves[w];points.insert(points.end(),wave.flexible.begin(),wave.flexible.end());
            countries.push_back(wave.line);qty+=wave.items;names.push_back(wave.name);value+=pools.at(p->finish).dual[w];
            require(p->finish>=wave.created&&p->finish-wave.created<=43200,"priced group failed clock");
        }
        std::sort(points.begin(),points.end());points.erase(std::unique(points.begin(),points.end()),points.end());
        std::sort(countries.begin(),countries.end());countries.erase(std::unique(countries.begin(),countries.end()),countries.end());
        const auto [cost,count]=in.sorted_cost(points);
        require(cost==p->cost && value-cost>1e-5 && names.size()<=24 && countries.size()<=7 && qty>0&&qty<=85000,
                "full independent pricing-column check failed");
        std::sort(names.begin(),names.end());
        table<<(p->finish-day)/3600<<'\t'<<cost<<'\t'<<value<<'\t'<<(value-cost)<<'\t'<<names.size()<<'\t'<<qty
             <<'\t'<<countries.size()<<'\t';
        for(int i=0;i<int(names.size());++i){if(i)table<<',';table<<names[i];}table<<'\n';
    }
    table.flush();require(table.good(),"pricing TSV write failed");
    if(!trace_members.empty()) {
        std::ofstream file(out.string()+".trace.tsv",std::ios::binary);int matches=0;
        for(const auto& trace:traces) if(!trace.empty()) {file<<trace<<"\n";++matches;}
        std::cout<<"retained generating jobs for requested target "<<matches<<std::endl;
    }
    std::cout<<"positive distinct "<<columns.size()<<" rechecked and emitted "<<emitted.size()
             <<" best surplus "<<(ordered.empty()?0:ordered.front()->surplus)<<std::endl;
    return 0;
}
