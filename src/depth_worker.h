// One private depth buffer. Main is the only producer and consumer.
// Idle -> Running -> Projected -> Rasterized -> Ready -> Idle. Never block a draw on this worker.
class DepthWorker {
    enum State { Idle, Running, Projected, Rasterized, Ready };
    std::atomic<State> state{Idle};
    std::atomic<bool> stopping{false};
    HANDLE wake=nullptr;
    std::thread thread;
    HiZState view;
    ProjectedRange range;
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
            ProjectGeometry(view,range,0,1);
            state.store(Projected,std::memory_order_release);
            // Match legacy band boundaries for dense views, including
            // the original rounding at the first pixel of each band.
            const unsigned bands=range.tris.size()>=1400 ? slices : 1;
            for (unsigned i=0;i<bands;++i) {
                const int y0=(view.mipH*i/bands)*4, y1=(view.mipH*(i+1)/bands)*4;
                if (view.useAVX2) RasterizeBand_AVX2(y0,y1,0,false,view,&range,1,false);
                else RasterizeBand_SSE2(y0,y1,0,false,view,&range,1,false);
                BuildMipBand(y0,y1,view);
            }
            // Both buffers are immutable now. A draw may import depth while
            // the worker evaluates bounds, without a second raster pass.
            state.store(Rasterized,std::memory_order_release);
            models.evaluate(view);
            props.evaluate(view);
            state.store(Ready,std::memory_order_release);
        }
    }
public:
    bool start() {
        if (wake) return true;
        wake=CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!wake) return false;
        stopping.store(false);
        try { thread=std::thread([this]{run();}); }
        catch (...) { CloseHandle(wake); wake=nullptr; return false; }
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
        for (auto& row:camera.m) for (float v:row) if (!std::isfinite(v)) return false;
        state.store(Idle,std::memory_order_relaxed);
        if (!initialized || generation!=map) {
            try {
                view.tris=src.tris;
                range.tris.reserve(view.tris.size());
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
        state.store(Running,std::memory_order_release);
        SetEvent(wake);
        ++attempts;
        frame::depthStarts.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    bool ready() const { return state.load(std::memory_order_acquire)==Ready; }
    bool copyProjection(const HiZState& dest,uint64_t map,unsigned workers,ProjectedRange& out) {
        const State cur=state.load(std::memory_order_acquire);
        if ((cur!=Projected && cur!=Rasterized && cur!=Ready) || depthTaken || projectionUsed || !matches(dest,map,workers)) return false;
        // Both kernels only read range until the owner publishes another job.
        try { out=range; } catch (...) { return false; }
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
        CloseHandle(wake);
        wake=nullptr;
        state.store(Idle);
        initialized=false;
        attempts=used=cooldown=0;
    }
};
