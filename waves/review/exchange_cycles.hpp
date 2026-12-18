// This module is included after Search, which supplies the exact route geometry.
// A directed edge i -> j puts wave i into the slot vacated by wave j. Selecting
// a cycle over distinct groups makes the sum of edge deltas the exact change.
static std::pair<int,Seconds> exchange_cycles(Search& search,int order_count,int shortlist,
                                             int threads,unsigned seed_value) {
    const auto& in=search.in;
    auto& groups=search.groups;
    auto& owner=search.owner;
    const auto& ends=search.ends;
    const int n=int(owner.size()),k=int(groups.size());
    const int missing=std::numeric_limits<int>::max()/8;
    std::vector<std::vector<int>> members(k);
    for(int w=0;w<n;++w)members[owner[w]].push_back(w);
    std::vector<int> removal(n);
    for(int w=0;w<n;++w)removal[w]=groups[owner[w]].removal(in,in.waves[w]);
    std::vector<int> edges(std::size_t(n)*n,missing);
    auto parallel=[&](auto task) {
        std::vector<std::thread> workers;
        for(int t=1;t<threads;++t)workers.emplace_back(task);
        task();for(auto& worker:workers)worker.join();
    };
    std::atomic<int> cursor{0};
    parallel([&]{
        for (;;) {
            const int i=cursor.fetch_add(1,std::memory_order_relaxed);if(i>=n)break;
            const int from=owner[i];
            if(!search.active_group(from))continue;
            for(int g=0;g<k;++g) {
                if(g==from || ends[g]!=ends[from] || !search.active_group(g) || !search.permits_clock(i,g))continue;
                for(int j:members[g]) {
                    if(!groups[g].allows_replacement(in,j,i))continue;
                    const int change=groups[g].replacement(in,in.waves[j],in.waves[i]);
                    // These vertex potentials telescope to zero around each cycle.
                    edges[i*n+j]=change+removal[i]-removal[j];
                }
            }
        }
    });
    std::vector<std::vector<std::pair<int,int>>> incoming(n);
    std::size_t edge_count=0;
    for(int j=0;j<n;++j) {
        std::vector<std::pair<int,int>> all;
        for(int i=0;i<n;++i)if(edges[i*n+j]!=missing)all.emplace_back(edges[i*n+j],i);
        edge_count+=all.size();std::sort(all.begin(),all.end());
        std::vector<int> per_source(k);
        for(auto [cost,i]:all) {
            if(per_source[owner[i]]>=4)continue;
            incoming[j].emplace_back(i,cost);++per_source[owner[i]];
            if(int(incoming[j].size())>=shortlist)break;
        }
    }
    struct Cycle {int cost;std::vector<int> path;};
    std::vector<Cycle> found,short_by_start(n);
    std::atomic<int> tri_cursor{0};std::atomic<Seconds> checked{0};
    parallel([&]{
        Seconds local=0;
        for (;;) {
            const int a=tri_cursor.fetch_add(1,std::memory_order_relaxed);if(a>=n)break;
            if(!search.active_group(owner[a]))continue;
            int best=0;std::vector<int> path;
            for(int b=a+1;b<n;++b) {
                const int ab=edges[a*n+b];if(ab==missing)continue;
                if(edges[b*n+a]!=missing && ab+edges[b*n+a]<best) {
                    best=ab+edges[b*n+a];path={a,b};
                }
                for(int c=a+1;c<n;++c) {
                    const int bc=edges[b*n+c],ca=edges[c*n+a];
                    if(bc==missing||ca==missing)continue;
                    ++local;
                    if(ab+bc+ca<best) {best=ab+bc+ca;path={a,b,c};}
                }
            }
            if(best<0)short_by_start[a]={best,std::move(path)};
        }
        checked.fetch_add(local,std::memory_order_relaxed);
    });
    for(auto& cycle:short_by_start)if(cycle.cost<0)found.push_back(std::move(cycle));
    const auto short_cycles=found.size();
    std::mt19937 random(seed_value);
    for(int trial=0;trial<order_count;++trial) {
        std::vector<int> order(k),rank(k);
        std::iota(order.begin(),order.end(),0);
        for(int i=k-1;i>0;--i)std::swap(order[i],order[int(random()%unsigned(i+1))]);
        for(int i=0;i<k;++i)rank[order[i]]=i;
        std::vector<Cycle> discovered(n);
        std::atomic<int> start_cursor{0};
        parallel([&]{
            std::vector<int> dist(n),pred(n);
            for (;;) {
                const int s=start_cursor.fetch_add(1,std::memory_order_relaxed);if(s>=n)break;
                const int first=owner[s];if(!search.active_group(first))continue;
                std::fill(dist.begin(),dist.end(),missing);std::fill(pred.begin(),pred.end(),-1);dist[s]=0;
                int best=0,end=-1;
                for(int at=rank[first]+1;at<k;++at) {
                    const int g=order[at];if(ends[g]!=ends[first])continue;
                    for(int j:members[g]) {
                        int cost=edges[s*n+j],previous=cost==missing?-1:s;
                        for(auto [i,price]:incoming[j]) {
                            if(rank[owner[i]]>=at||dist[i]==missing)continue;
                            const int next=dist[i]+price;
                            if(next<cost){cost=next;previous=i;}
                        }
                        dist[j]=cost;pred[j]=previous;
                        if(cost!=missing && edges[j*n+s]!=missing && cost+edges[j*n+s]<best) {
                            best=cost+edges[j*n+s];end=j;
                        }
                    }
                }
                if(best<0) {
                    std::vector<int> path;
                    for(int i=end;i!=s;i=pred[i]){require(i>=0,"broken ordered-cycle trace");path.push_back(i);}
                    path.push_back(s);std::reverse(path.begin(),path.end());
                    discovered[s]={best,std::move(path)};
                }
            }
        });
        for(auto& cycle:discovered)if(cycle.cost<0)found.push_back(std::move(cycle));
    }
    std::sort(found.begin(),found.end(),[](const auto& a,const auto& b){
        return std::tie(a.cost,a.path)<std::tie(b.cost,b.path);
    });
    std::vector<bool> touched(k,false);
    int accepted=0,longest=0;Seconds saved=0;
    for(const auto& candidate:found) {
        const auto& path=candidate.path;const int len=int(path.size());
        std::vector<int> recipient(len);
        bool conflict=false;Seconds before=0;
        for(int i=0;i<len;++i) {
            const int g=owner[path[i]];
            if(touched[g]){conflict=true;break;}
            recipient[i]=owner[path[(i+1)%len]];
            if(std::find(recipient.begin(),recipient.begin()+i,recipient[i])!=recipient.begin()+i){conflict=true;break;}
            before+=groups[g].cost;
        }
        if(conflict)continue;
        for(int w:path)groups[owner[w]].update(in,in.waves[w],false);
        Seconds after=0;
        for(int i=0;i<len;++i) {
            const int w=path[i],g=recipient[i];
            groups[g].update(in,in.waves[w],true);owner[w]=g;touched[g]=true;
            require(groups[g].wave_count<=24&&groups[g].item_count<=85000&&groups[g].different_lines<=7,
                    "cycle violated a group capacity");
            after+=groups[g].cost;
        }
        require(after-before==candidate.cost,"arc sum did not equal the executed route change");
        ++accepted;saved+=before-after;longest=std::max(longest,len);
    }
    std::cout<<"directed edges "<<edge_count<<" exact three-cycles "<<checked.load()
             <<" improving short representatives "<<short_cycles<<" improving DAG candidates "<<found.size()-short_cycles
             <<" applied "<<accepted<<" longest "<<longest<<" saved "<<saved<<std::endl;
    return {accepted,saved};
}
