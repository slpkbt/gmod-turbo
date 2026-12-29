// One private depth buffer. Main is the only producer and consumer.
// Idle -> Running -> Projected -> Rasterized -> Ready -> Idle. Never block a draw on this worker.
class DepthWorker {
    enum State { Idle, Running, Projected, Rasterized, Ready };
    std::atomic<State> state{Idle};
    std::atomic<bool> stopping{false};
    HANDLE wake=nullptr;
    std::thread thread;
    HiZState view;
    PropPrepass banks[2];
    PropPrepass* incoming=&banks[0];
    PropPrepass* published=&banks[1];
    ProjectedRange ranges[2];
    unsigned parts=1;
    ProjectionPolicy splitPolicy, rasterPolicy[2];
    unsigned bands=1;
    bool preserveEdges=false, rasterAssist=true;
    enum Job { Geometry, DepthRows };
    Job job=Geometry;
    HANDLE assist=nullptr, finished=nullptr;
    std::thread helper;
    std::atomic<bool> retire{false};
    enum Claim { Free, Pending, Taken };
    std::atomic<Claim> claim{Free};

    void help() {
        while (WaitForSingleObject(assist,INFINITE)==WAIT_OBJECT_0) {
            if (retire.load(std::memory_order_acquire)) return;
            Claim expected=Pending;
            if (!claim.compare_exchange_strong(expected,Taken,std::memory_order_acquire)) continue;
            if (job==Geometry) {
                ProjectGeometry(view,ranges[1],1,2);
                frame::depthSplit.fetch_add(1,std::memory_order_relaxed);
            } else {
                drawBands(1,2);
                frame::depthRasterSplit.fetch_add(1,std::memory_order_relaxed);
            }
            SetEvent(finished);
        }
    }

    void dispatch(Job next) {
        job=next;
        claim.store(Pending,std::memory_order_release);
        SetEvent(assist);
    }
    // Only the background coordinator joins. Take the second half
    // locally if the scheduler hasn't started it yet.
    void joinHelper() {
        Claim expected=Pending;
        if (claim.compare_exchange_strong(expected,Free,std::memory_order_acq_rel)) {
            if (job==Geometry) ProjectGeometry(view,ranges[1],1,2);
            else drawBands(1,2);
        } else {
            WaitForSingleObject(finished,INFINITE);
            claim.store(Free,std::memory_order_release);
        }
    }
    void project() {
        const bool eligible=helper.joinable() && slices>=5 && view.tris.size()>=3072;
        const bool split=eligible && splitPolicy.choose();
        const auto start=eligible ? frame::now() : 0;
        parts=split ? 2 : 1;
        if (split) dispatch(Geometry);
        ProjectGeometry(view,ranges[0],0,parts);
        if (split) joinHelper();
        if (eligible) splitPolicy.record(split,frame::now()-start);
    }
    int splitY=0;
    // Count span starts and ends without walking every covered row.
    // Assign a little more to the coordinator, which starts immediately.
    int partition() const {
        int changes[kHiZMaxH+1]{};
        int total=0;
        for (unsigned part=0;part<parts;++part) {
            for (const auto& t:ranges[part].tris) {
                const int cost=16+t.maxX-t.minX+1;
                changes[t.minY]+=cost;
                changes[t.maxY+1]-=cost;
                total+=(t.maxY-t.minY+1)*cost;
            }
        }
        int row=0, sum=0, target=total/2+total/20, nearest=target;
        int cut=view.mipH/2*4;
        for (int y=0;y<view.h-4;y+=4) {
            for (int r=y;r<y+4;++r) {
                row+=changes[r];
                sum+=row;
            }
            const int distance=std::abs(sum-target);
            if (distance<nearest) { nearest=distance; cut=y+4; }
            if (sum>=target) break;
        }
        return cut;
    }
    // Each worker owns complete four-row mip cells. Preserve the original
    // floating point edge origin for every triangle in the serial layout.
    void drawBands(unsigned first,unsigned stride) {
        for (unsigned i=first;i<bands;i+=stride) {
            const int y0=preserveEdges ? (i ? splitY : 0) : int(view.mipH*i/bands)*4;
            const int y1=preserveEdges ? (i ? view.h : splitY) : int(view.mipH*(i+1)/bands)*4;
            if (view.useAVX2) RasterizeBand_AVX2(y0,y1,0,false,view,ranges,parts,preserveEdges);
            else RasterizeBand_SSE2(y0,y1,0,false,view,ranges,parts,preserveEdges);
            BuildMipBand(y0,y1,view);
        }
    }
    void raster() {
        const auto count=ranges[0].tris.size()+(parts==2 ? ranges[1].tris.size() : 0);
        const auto pixels=ranges[0].pixels+(parts==2 ? ranges[1].pixels : 0);
        const bool dense=count>=1400;
        auto& policy=rasterPolicy[dense];
        const bool eligible=rasterAssist && helper.joinable() && slices>=5 && pixels>=24000;
        const bool split=eligible && policy.choose();
        const auto start=eligible ? frame::now() : 0;
        bands=dense ? slices : (split ? 2u : 1u);
        preserveEdges=split && !dense;
        if (preserveEdges) splitY=partition();
        if (split) dispatch(DepthRows);
        drawBands(0,split ? 2 : 1);
        if (split) joinHelper();
        if (eligible) policy.record(split,frame::now()-start);
    }
    uint64_t generation=0;
    unsigned slices=0;
    unsigned attempts=0, used=0, cooldown=0;
    bool initialized=false;

    bool projectionUsed=false,depthTaken=false;
    bool matches(const HiZState& dest, uint64_t map, unsigned workers) const {
        return map==generation && workers+1==slices && view.useAVX2==dest.useAVX2 &&
            dest.w==view.w && dest.h==view.h && dest.mipW==view.mipW && dest.mipH==view.mipH &&
            !std::memcmp(&view.mat,&dest.mat,sizeof(VMatrix));
    }

    // Never retain an engine pointer. The draw path rechecks current bounds
    // even after importing an exact result into the current matrix generation.
    struct BoundsBatch {
        struct Entry {
            Vec3 origin,lo,hi;
            unsigned key;
            ProjectedBox box;
            bool onScreen,hidden;
        };
        Entry entries[512];
        unsigned count=0;
        void capture(const ModelCandidates& list) {
            count=0;
            if (!list.collect || list.size<32) return;
            for (unsigned i=0;i<list.size && count<512;++i) {
                const auto key=list.active[i];
                if (list.seen[key]!=list.view) continue;
                const auto& src=list.items[key];
                auto& e=entries[count++];
                e.origin=src.origin; e.lo=src.mins; e.hi=src.maxs; e.key=key;
            }
        }
        void evaluate(const HiZState& buffer) {
            for (unsigned i=0;i<count;++i) {
                auto& e=entries[i];
                e.onScreen=ProjectModelBox(e.origin,e.lo,e.hi,e.box,buffer);
                e.hidden=e.onScreen && TestModelBox(e.box,buffer);
            }
        }
        unsigned merge(ModelCandidates& list) const {
            if (!list.collect) return 0;
            unsigned accepted=0;
            for (unsigned i=0;i<count;++i) {
                const auto& e=entries[i];
                auto& dest=list.items[e.key];
                if (!list.touched[e.key] ||
                    std::memcmp(&dest.origin,&e.origin,sizeof(Vec3)) ||
                    std::memcmp(&dest.mins,&e.lo,sizeof(Vec3)) ||
                    std::memcmp(&dest.maxs,&e.hi,sizeof(Vec3))) continue;
                dest.matrixId=list.matrixId;
                dest.onScreen=e.onScreen;
                if (e.onScreen) dest.box=e.box;
                dest.tested=true;
                dest.hidden=e.hidden;
                ++accepted;
            }
            return accepted;
        }
    } models,props;

    void run() {
        while (WaitForSingleObject(wake,INFINITE)==WAIT_OBJECT_0) {
            if (stopping.load(std::memory_order_acquire)) return;
            if (state.load(std::memory_order_acquire)!=Running) continue;
            project();
            state.store(Projected,std::memory_order_release);
            raster();
            // Both buffers are immutable now. A draw may import depth while
            // the worker evaluates bounds, without a second raster pass.
            state.store(Rasterized,std::memory_order_release);
            published->build(view);
            models.evaluate(view);
            props.evaluate(view);
            state.store(Ready,std::memory_order_release);
        }
    }
public:
    bool start(bool allowHelper=true,bool allowRaster=true) {
        if (wake) return true;
        rasterAssist=allowRaster;
        wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!wake) return false;
        stopping.store(false);
        try { thread=std::thread([this]{run();}); }
        catch (...) { CloseHandle(wake); wake=nullptr; return false; }
        if (allowHelper) {
            retire.store(false);
            assist=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            finished=CreateEventW(nullptr,FALSE,FALSE,nullptr);
            if (assist && finished) {
                try { helper=std::thread([this]{help();}); }
                catch (...) {} // Single-worker path remains available.
            }
        }
        return true;
    }
    bool submit(const HiZState& src, const VMatrix& camera, uint64_t map, unsigned workers) {
        if (!wake || workers<2 || workers>4 || src.tris.size()<2048 ||
            (src.hasRasterMat && !std::memcmp(&src.lastRasterMat,&camera,sizeof(camera)))) return false;
        if (cooldown) { --cooldown; return false; }
        if (attempts>=32) {
            if (used<8) cooldown=256;
            attempts=used=0;
            if (cooldown) return false;
        }
        const State old=state.load(std::memory_order_acquire);
        if (old==Running || old==Projected || old==Rasterized) return false;
        if (old==Ready && !depthTaken && generation==map && slices==workers+1 && view.w==src.w &&
            view.h==src.h && view.useAVX2==src.useAVX2 &&
            !std::memcmp(&view.mat,&camera,sizeof(camera))) return false;
        if (!ValidProjection(camera)) return false;
        state.store(Idle,std::memory_order_relaxed);
        if (!initialized || generation!=map) {
            try {
                view.tris=src.tris;
                view.blocks=src.blocks;
                ranges[0].tris.reserve(view.tris.size()+3);
                if (helper.joinable()) ranges[1].tris.reserve((view.tris.size()+1)/2+4);
                splitPolicy={};
                for (auto& policy:rasterPolicy) policy={};
            } catch (...) { initialized=false; return false; }
            initialized=true;
            generation=map;
        }
        view.w=src.w; view.h=src.h; view.mipW=src.mipW; view.mipH=src.mipH;
        view.useAVX2=src.useAVX2;
        view.mat=camera;
        slices=workers+1;
        projectionUsed=depthTaken=false;
        models.capture(g_models);
        props.capture(g_propModels);
        std::swap(published,incoming);
        const auto pass=g_renderFrame.load(std::memory_order_relaxed);
        if (pass-published->pass>1) published->size=0;
        published->camera=g_camOrigin;
        published->preset=g_cfg.preset;
        incoming->size=0;
        state.store(Running,std::memory_order_release);
        SetEvent(wake);
        ++attempts;
        frame::depthStarts.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    PropPrepass::Packet* remember(void** handles,unsigned n,uint64_t pass) {
        if (!wake || cooldown) return nullptr;
        return incoming->capture(handles,n,pass);
    }
    PropPrepass::Packet* commands(const PropPrepass::Packet& current,const HiZState& dest,
                                  uint64_t map,unsigned workers) {
        const auto stage=state.load(std::memory_order_acquire);
        if (!depthTaken || (stage!=Idle && stage!=Ready) || !matches(dest,map,workers)) return nullptr;
        return published->find(current,g_camOrigin,g_cfg.preset);
    }
    bool ready() const { return state.load(std::memory_order_acquire)==Ready; }
    bool copyProjection(const HiZState& dest,uint64_t map,unsigned workers,ProjectedRange& out) {
        const State cur=state.load(std::memory_order_acquire);
        if ((cur!=Projected && cur!=Rasterized && cur!=Ready) || depthTaken || projectionUsed || !matches(dest,map,workers)) return false;
        // Both kernels only read range until the owner publishes another job.
        try {
            const auto n=ranges[0].tris.size()+(parts==2 ? ranges[1].tris.size() : 0);
            out.tris.reserve(n);
            out=ranges[0];
            if (parts==2) {
                const auto& second=ranges[1];
                out.tris.insert(out.tris.end(),second.tris.begin(),second.tris.end());
                out.pixels+=second.pixels;
            }
        } catch (...) { return false; }
        projectionUsed=true;
        ++used;
        frame::projectionHits.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    bool consume(HiZState& dest, uint64_t map, unsigned workers) {
        const auto stage=state.load(std::memory_order_acquire);
        if (depthTaken || (stage!=Ready && stage!=Rasterized)) return false;
        bool valid=matches(dest,map,workers);
        if (valid) {
            std::memcpy(dest.invW,view.invW,sizeof(float)*dest.w*dest.h);
            std::memcpy(dest.mipMin,view.mipMin,sizeof(float)*dest.mipW*dest.mipH);
            if (!projectionUsed) ++used;
            depthTaken=true;
            const auto merged=stage==Ready ? models.merge(g_models)+props.merge(g_propModels) : 0;
            if (stage==Rasterized) frame::depthOverlap.fetch_add(1,std::memory_order_relaxed);
            frame::earlyBoxes.fetch_add(merged,std::memory_order_relaxed);
            frame::depthHits.fetch_add(1,std::memory_order_relaxed);
        }
        if (stage==Ready) state.store(Idle,std::memory_order_release);
        return valid;
    }
    void shutdown() {
        if (!wake) return;
        stopping.store(true,std::memory_order_release);
        SetEvent(wake);
        thread.join();
        // Keep the helper alive until the last in-flight join finishes.
        if (helper.joinable()) {
            retire.store(true,std::memory_order_release);
            SetEvent(assist);
            helper.join();
        }
        if (assist) CloseHandle(assist);
        if (finished) CloseHandle(finished);
        assist=finished=nullptr;
        CloseHandle(wake);
        wake=nullptr;
        state.store(Idle);
        published->size=incoming->size=0;
        depthTaken=false;
        initialized=false;
        attempts=used=cooldown=0;
    }
};
