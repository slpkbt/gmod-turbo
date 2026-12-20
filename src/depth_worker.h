// One private depth buffer. Main is the only producer and consumer.
// Idle -> Running -> Ready -> Idle. Never block a draw on this worker.
class DepthWorker {
    enum State { Idle, Running, Ready };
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

    void run() {
        while (WaitForSingleObject(wake,INFINITE)==WAIT_OBJECT_0) {
            if (stopping.load(std::memory_order_acquire)) return;
            if (state.load(std::memory_order_acquire)!=Running) continue;
            ProjectGeometry(view,range,0,1);
            // Match legacy band boundaries for dense views, including
            // the original rounding at the first pixel of each band.
            const unsigned bands=range.tris.size()>=1400 ? slices : 1;
            for (unsigned i=0;i<bands;++i) {
                const int y0=(view.mipH*i/bands)*4, y1=(view.mipH*(i+1)/bands)*4;
                if (view.useAVX2) RasterizeBand_AVX2(y0,y1,0,false,view,&range,1,false);
                else RasterizeBand_SSE2(y0,y1,0,false,view,&range,1,false);
                BuildMipBand(y0,y1,view);
            }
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
        if (old==Running) return false;
        if (old==Ready && generation==map && slices==workers+1 && view.w==src.w &&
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
        state.store(Running,std::memory_order_release);
        SetEvent(wake);
        ++attempts;
        frame::depthStarts.fetch_add(1,std::memory_order_relaxed);
        return true;
    }
    bool ready() const { return state.load(std::memory_order_acquire)==Ready; }
    bool consume(HiZState& dest, uint64_t map, unsigned workers) {
        if (!ready()) return false;
        bool valid=map==generation && workers+1==slices && view.useAVX2==dest.useAVX2 &&
            dest.w==view.w && dest.h==view.h && dest.mipW==view.mipW && dest.mipH==view.mipH &&
            !std::memcmp(&view.mat,&dest.mat,sizeof(VMatrix));
        if (valid) {
            std::memcpy(dest.invW,view.invW,sizeof(float)*dest.w*dest.h);
            std::memcpy(dest.mipMin,view.mipMin,sizeof(float)*dest.mipW*dest.mipH);
            ++used;
            frame::depthHits.fetch_add(1,std::memory_order_relaxed);
        }
        state.store(Idle,std::memory_order_release);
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
