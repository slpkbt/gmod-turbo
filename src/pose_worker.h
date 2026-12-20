// Included in render_turbo.cpp after the matrix kernel. No engine objects
// are dereferenced here. A cache line owns both its immutable input bank
// and its worker output until the release of busy.
struct PoseTask {
    Matrix3x4* input = nullptr;
    Matrix3x4 alternate[kMaxCachedBones];
    Matrix3x4 output[kMaxCachedBones];
    Vec3 delta{};
    int count = 0;
    bool valid = false; // protected by the parent cache lock
    std::atomic<bool> busy{false};

    void execute() {
        CopyAndTranslateBones(output,input,count,delta.x,delta.y,delta.z);
        busy.store(false,std::memory_order_release);
    }
    // Caller owns the slot lock. Never wait for an in-flight transform.
    void invalidate(Matrix3x4*& live, Matrix3x4* primary) {
        valid = false;
        if (busy.load(std::memory_order_acquire) && live == input)
            live = live == primary ? alternate : primary;
    }
    bool matches(Vec3 d) const {
        return valid && !std::memcmp(&delta,&d,sizeof(d));
    }
    bool copy(Matrix3x4* dst, int n, Vec3 d) const {
        if (!matches(d) || n>count || busy.load(std::memory_order_acquire)) return false;
        std::memcpy(dst,output,n*sizeof(*dst));
        return true;
    }
};

// Single main-thread producer. Publish during animation and drain leftovers at the view boundary.
// An incomplete batch never stalls drawing. The normal synchronous kernel
// handles an early request, changed inputs, missing worker or saturated ring.
class PoseWorker {
    static constexpr unsigned capacity = 256;
    PoseTask* queue[capacity]{};
    unsigned head = 0;
    alignas(64) std::atomic<unsigned> published{0};
    alignas(64) std::atomic<unsigned> tail{0};
    HANDLE event = nullptr;
    std::thread worker;
    std::atomic<bool> stopping{false};
    void run() {
        unsigned cursor = 0;
        for (;;) {
            if (WaitForSingleObject(event,INFINITE) != WAIT_OBJECT_0) return;
            const bool stop = stopping.load(std::memory_order_acquire);
            const unsigned end = published.load(std::memory_order_acquire);
            while (cursor != end) {
                queue[cursor++ % capacity]->execute();
            }
            tail.store(cursor,std::memory_order_release);
            if (stop) return;
        }
    }
public:
    bool start() {
        if (event) return true;
        event = CreateEventW(nullptr,FALSE,FALSE,nullptr);
        if (!event) return false;
        stopping.store(false);
        head = 0;
        lastPass=~uint64_t(0);
        tail.store(0);
        published.store(0);
        try { worker = std::thread([this]{ run(); }); }
        catch (...) { CloseHandle(event); event=nullptr; return false; }
        return true;
    }
    bool submit(PoseTask& job, Matrix3x4* bank, int n, Vec3 delta) {
        if (!event || n<=0 || n>kMaxCachedBones || job.matches(delta) ||
            job.busy.load(std::memory_order_acquire) ||
            head-tail.load(std::memory_order_acquire)>=capacity) return false;
        job.input=bank;
        job.delta=delta;
        job.count=n;
        job.valid=true;
        job.busy.store(true,std::memory_order_release);
        queue[head++ % capacity]=&job;
        return true;
    }
    // The first pose gets the full animation pass as lead time. Publish
    // subsequent groups together to limit event traffic in crowded views.
    void publishAnimation(uint64_t pass) {
        if (head==published.load(std::memory_order_relaxed)) return;
        if (pass!=lastPass || head-published.load(std::memory_order_relaxed)>=4) {
            lastPass=pass;
            flush();
        }
    }
private:
    uint64_t lastPass=~uint64_t(0);
public:
    void flush() {
        if (head==published.load(std::memory_order_relaxed)) return;
        published.store(head,std::memory_order_release);
        SetEvent(event);
    }
    void shutdown() {
        if (!event) return;
        flush();
        stopping.store(true,std::memory_order_release);
        SetEvent(event);
        worker.join();
        CloseHandle(event);
        event=nullptr;
    }
};
