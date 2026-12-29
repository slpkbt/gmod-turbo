// Uses production kernels and a file-backed substitute for Source's BSP reader.
#include "../src/render_turbo.cpp"
#include <cassert>
#include <memory>
#include <limits>
TurboConfig g_cfg;
TurboStats g_stats;
WorkshopHudState g_hud;
void TurboLog(const char*, ...) {}
static bool joining;
static unsigned worldFrames;
bool FastJoin_IsInProgress() { return joining; }
void FastJoin_OnFirstWorldFrame() { ++worldFrames; joining=false; }
DWORD_PTR EnginePatch_GetHiZWorkerMask() { return 0; }
uint32_t EnginePatch_GetHiZWorkerCount() { return 4; }
bool EnginePatch_HasAVX2() {
    uint32_t eax = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));
    if (eax < 7) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(1), "c"(0));
    if (!(ecx & (1u << 12))) return false;
    if ((ecx & ((1u << 27) | (1u << 28))) != ((1u << 27) | (1u << 28))) return false;
    uint32_t xcr0Lo = 0, xcr0Hi = 0;
    __asm__ volatile("xgetbv" : "=a"(xcr0Lo), "=d"(xcr0Hi) : "c"(0));
    if ((xcr0Lo & 0x6u) != 0x6u) return false;
    __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(7), "c"(0));
    return (ebx & (1u << 5)) != 0;
}
static int readFile(void*, void* out, int size, void* f) { return int(fread(out,1,size,(FILE*)f)); }
static void* openFile(void*, const char* name, const char*, const char*) { return fopen(name,"rb"); }
static void closeFile(void*,void* f) { fclose((FILE*)f); }
static void seekFile(void*,void* f,int pos,int mode) { fseek((FILE*)f,pos,mode); }

static VMatrix view(int i) {
    float a = i * .035f, s = sinf(a), c = cosf(a);
    return {{{-s,c,0,0},{0,0,1.6f,-180},{0,0,1,0},{c,s,0,200}}};
}
struct PropFixture { void** vt; Vec3 pos; };
static DWORD owner;
static VMatrix camera;
static std::vector<void*> submitted;
static unsigned calls, boundsCalls;
static const Vec3& propOrigin(void* ptr) {
    assert(owner==GetCurrentThreadId());
    return static_cast<PropFixture*>(ptr)->pos;
}
static void propBounds(void*,Vec3& lo,Vec3& hi) {
    assert(owner==GetCurrentThreadId());
    ++boundsCalls;
    lo={-3,-2,-1}; hi={3,2,1};
}
static const VMatrix& currentView(void*) {
    assert(owner==GetCurrentThreadId());
    return camera;
}
static void submitProps(void*,void** handles,int n,bool,bool) {
    assert(owner==GetCurrentThreadId());
    ++calls;
    submitted.assign(handles,handles+n);
}
static bool ScalarBox(const Vec3& org, const Vec3& bmin, const Vec3& bmax, ProjectedBox& box, const HiZState& view=g_hiz) {
    // Conservative +24 unit AABB padding on every axis so peeking limbs/weapons NEVER pop
    float x0 = org.x + bmin.x - 24.0f, x1 = org.x + bmax.x + 24.0f;
    float y0 = org.y + bmin.y - 24.0f, y1 = org.y + bmax.y + 24.0f;
    float z0 = org.z + bmin.z - 24.0f, z1 = org.z + bmax.z + 24.0f;

    float minSX = 1e9f, maxSX = -1e9f, minSY = 1e9f, maxSY = -1e9f;
    float maxBoxInvW = 0.0f;

    const Vec3 corners[8] = {
        {x0,y0,z0}, {x1,y0,z0}, {x0,y1,z0}, {x1,y1,z0},
        {x0,y0,z1}, {x1,y0,z1}, {x0,y1,z1}, {x1,y1,z1}
    };
    for (int i = 0; i < 8; ++i) {
        float sx, sy, iw;
        if (!ProjectPointInvW(view.mat, corners[i], sx, sy, iw,view)) {
            return false; // Straddles near plane -> never cull
        }
        if (sx < minSX) minSX = sx;
        if (sx > maxSX) maxSX = sx;
        if (sy < minSY) minSY = sy;
        if (sy > maxSY) maxSY = sy;
        if (iw > maxBoxInvW) maxBoxInvW = iw;
    }

    const int W    = view.w;
    const int H    = view.h;

    int ix0 = std::max(0, static_cast<int>(std::floor(minSX)));
    int ix1 = std::min(W - 1, static_cast<int>(std::ceil(maxSX)));
    int iy0 = std::max(0, static_cast<int>(std::floor(minSY)));
    int iy1 = std::min(H - 1, static_cast<int>(std::ceil(maxSY)));
    if (ix0 > ix1 || iy0 > iy1) return false; // Completely off-screen (Source frustum handles it)

    // Require solid wall to be strictly >= 3% closer across EVERY covered Hi-Z cell
    const float thresholdInvW = maxBoxInvW * 1.03f;

    box = {ix0, ix1, iy0, iy1, thresholdInvW};
    return true;
}

static void checkCorners() {
    HiZState scene{};
    scene.w=320; scene.h=180;
    for (int j=0;j<180;++j) {
        scene.mat=view(j);
        scene.mat.m[3][2]=0.125f;
        for (int i=0;i<1024;++i) {
            Vec3 pos{float(i*43%3001-1500),float(i*73%2901-1450),float(i%450)};
            Vec3 lo{-16,-11,-5}, hi{12,21,64};
            ProjectedBox a{}, b{};
            assert(ScalarBox(pos,lo,hi,a,scene)==ProjectModelBox(pos,lo,hi,b,scene));
            assert(!memcmp(&a,&b,sizeof(a)));
        }
    }
}

#include "prop_commands.h"
static void checkPropHook() {
    checkCorners();
    owner=GetCurrentThreadId();
    void* engine[37]{};
    engine[36]=(void*)currentView;
    void** iface=engine;
    g_pEngineClient=&iface;
    void* vt[21]{};
    vt[1]=(void*)propOrigin;
    vt[20]=(void*)propBounds;
    std::vector<PropFixture> props(2049);
    std::vector<void*> handles;
    for (size_t i=0;i<props.size();++i) {
        props[i]={vt,{i%3==0?30000.0f:100.0f,float(i%9),10}};
        handles.push_back(i%13 ? &props[i] : nullptr);
    }
    g_origDrawStaticProps=submitProps;
    camera=view(47);
    g_hiz.needsRaster=true;
    auto run=[&](bool shadow=false,bool wire=false) {
        submitted.clear();
        calls=0;
        Hook_DrawStaticProps(nullptr,handles.data(),int(handles.size()),shadow,wire);
        assert(calls<=1);
        return submitted;
    };
    frame::parallel=0;
    unsigned expectedBounds=0;
    for (size_t i=0;i<handles.size();++i) expectedBounds+=handles[i] && i%3==0;
    boundsCalls=0;
    g_cfg.preset=TurboPreset::Quality;
    assert(run()==handles && boundsCalls==0 && g_hiz.needsRaster);
    g_cfg.preset=TurboPreset::Custom;
    const auto serial=run();
    assert(boundsCalls==expectedBounds);
    boundsCalls=0;
    assert(!serial.empty() && serial.size()<handles.size());
    frame::parallel=2;
    assert(run()==serial);
    assert(boundsCalls==expectedBounds);
    assert(run(true)==handles);
    assert(run(false,true)==handles);
    camera=view(48);
    assert(run()==handles);
    camera=view(47);
    for(auto& p:props) p.pos.x=30000.0f;
    assert(run().empty() && calls==0);
    // Real RP maps often submit less than 512 props per call.
    handles.resize(319);
    for (unsigned i=0;i<handles.size();++i)
        props[i].pos={float(500+i),float(int(i)-150),10};
    const bool wasEnabled=frame::enabled.exchange(true);
    frame::workerBoxes=0;
    frame::owner=owner;
    frame::beginPass(0);
    assert(frame::sampling);
    for(int i=0;i<20;i++) {
        camera=view(i/2);
        g_hiz.needsRaster=true;
        props[7].pos.x+=10;
        frame::parallel=2;
        auto actual=run();
        assert(!frame::PassTimer::active);
        frame::parallel=0;
        assert(actual==run());
        frame::parallel=2;
        assert(run(true)==handles);
        assert(run(false,true)==handles);
    }
    assert((frame::workerBoxes.load()>0)==(g_jobPool.WorkerCount()>0));
    assert(frame::passTicks[frame::StaticDraw].load()>0);
    frame::enabled=false;
    frame::beginPass(0);
    assert(!frame::sampling);
    frame::enabled=wasEnabled;
    checkNativeProps();
    g_pEngineClient=nullptr;
    g_origDrawStaticProps=nullptr;
}
static void checkPoses() {
    PoseWorker w;
    BoneCacheSlot slot;
    PoseTask job;
    Matrix3x4 dst[128], ref[128];
    Vec3 d{4.25f,-2.5f,1.0f};
    for (int i=0;i<128;++i) for (int j=0;j<3;++j) for (int k=0;k<4;++k)
        slot.bones[i].m[j][k]=float(i-j*k)/13.0f;
    CopyAndTranslateBones(ref,slot.bones,128,d.x,d.y,d.z);
    assert(!w.submit(job,slot.bones,128,d));
    assert(w.start());
    assert(!w.submit(job,slot.bones,129,d));
    assert(w.submit(job,slot.bones,128,d));
    assert(!job.copy(dst,128,d)); // Not published yet.
    assert(!w.submit(job,slot.bones,128,d));
    auto* original = slot.bones;
    job.invalidate(slot.bones,slot.primary);
    assert(original!=slot.bones);
    std::memset(slot.bones,0,128*sizeof(*dst));
    w.shutdown();
    assert(!job.copy(dst,128,d));
    assert(!memcmp(job.output,ref,sizeof(ref)));
    assert(w.start());
    std::memcpy(slot.bones,original,sizeof(ref));
    for (int i=0; i<600; ++i) {
        int n=1+i%128;
        d.x+=.125f;
        assert(w.submit(job,slot.bones,n,d));
        w.flush();
        auto limit=GetTickCount64()+2000;
        while(job.busy.load()) { assert(GetTickCount64()<limit); YieldProcessor(); }
        assert(job.copy(dst,n,d));
        CopyAndTranslateBones(ref,slot.bones,n,d.x,d.y,d.z);
        assert(!memcmp(dst,ref,n*sizeof(*dst)));
        assert(!job.copy(dst,n+1,d));
        assert(!job.copy(dst,n,{0,0,0}));
    }
    auto early=std::make_unique<PoseTask[]>(6);
    for (unsigned i=0;i<6;++i) {
        assert(w.submit(early[i],slot.bones,128,d));
        w.publishAnimation(i<5 ? 12 : 13);
        if (i>0 && i<4) assert(early[i].busy.load());
        else {
            auto limit=GetTickCount64()+2000;
            while(early[i].busy.load()) {assert(GetTickCount64()<limit);YieldProcessor();}
            assert(early[i].copy(dst,128,d));
            CopyAndTranslateBones(ref,slot.bones,128,d.x,d.y,d.z);
            assert(!memcmp(dst,ref,sizeof(ref)));
        }
    }
    w.shutdown();
    assert(w.start());
    auto batch=std::make_unique<PoseTask[]>(257);
    for(int i=0;i<256;++i) assert(w.submit(batch[i],slot.bones,128,d));
    assert(!w.submit(batch[256],slot.bones,128,d));
    w.shutdown();
    for(int i=0;i<256;++i) assert(batch[i].copy(dst,128,d));
}

static int setups=0;
static double receivedTime;
static bool makePose(void*,Matrix3x4* dst,int n,int mask,double time) {
    receivedTime=time;
    if (!dst) return n==-1 && mask==-1;
    ++setups;
    for(int i=0;i<n;++i) for(int j=0;j<3;++j) for(int k=0;k<4;++k)
        dst[i].m[j][k]=float(i+j+k+setups);
    return true;
}
static void checkBoneHook() {
    owner=GetCurrentThreadId();
    frame::owner=owner;
    g_camValid=true;
    void* vt[2]{nullptr,(void*)propOrigin};
    PropFixture ent{vt,{1700,0,0}};
    auto storage=std::make_unique<PoseTask[]>(kBoneCacheSlots);
    auto slots=std::make_unique<BoneCacheSlot[]>(kBoneCacheSlots);
    g_poseStorage=storage.get();
    g_boneCache=slots.get();
    g_origSetupBones=makePose;
    assert(g_poses.start());
    Matrix3x4 pose[128], serial[128], parallel[128];
    const double time=12345.6789012345;
    std::thread native([&]{
        assert(Hook_SetupBones(&ent,nullptr,-1,-1,time));
    });
    native.join();
    assert(!std::memcmp(&receivedTime,&time,sizeof(time)));
    const double next=time+0.000000001;
    assert(Hook_SetupBones(&ent,pose,128,1,next));
    assert(!std::memcmp(&receivedTime,&next,sizeof(next)));
    assert(setups==1);
    ent.pos.y=7.25f;
    frame::parallel=1;
    PreparePose(&ent,ent.pos,g_renderFrame.load());
    assert(!storage[HashPtr(&ent)].busy.load());
    frame::parallel=0;
    assert(Hook_SetupBones(&ent,serial,128,1,0));
    auto& slot=slots[HashPtr(&ent)];
    assert(slot.wantsPose(g_renderFrame.load()+12));
    assert(!slot.wantsPose(g_renderFrame.load()+13));
    frame::parallel=1;
    PreparePose(&ent,ent.pos,g_renderFrame.load());
    auto& job=storage[HashPtr(&ent)];
    assert(job.busy.load());
    assert(Hook_SetupBones(&ent,parallel,128,1,0));
    assert(!memcmp(serial,parallel,sizeof(serial)) && !frame::poseHits.load());
    g_poses.flush();
    auto deadline=GetTickCount64()+2000;
    while(job.busy.load()) { assert(GetTickCount64()<deadline); YieldProcessor(); }
    assert(Hook_SetupBones(&ent,parallel,128,1,0));
    assert(frame::poseHits.load()==1 && !memcmp(serial,parallel,sizeof(serial)));
    ent.pos.y=9;
    assert(Hook_SetupBones(&ent,parallel,128,1,0));
    assert(frame::poseHits.load()==1 && memcmp(serial,parallel,sizeof(serial)));
    assert(Hook_SetupBones(&ent,parallel,128,3,0));
    assert(setups==2 && !job.valid);
    g_cfg.preset=TurboPreset::Quality;
    assert(Hook_SetupBones(&ent,parallel,128,3,time) && setups==3 && receivedTime==time);
    g_cfg.preset=TurboPreset::Custom;
    std::thread outside([&] {
        assert(Hook_SetupBones(&ent,parallel,128,3,next));
    });
    outside.join();
    assert(setups==4 && receivedTime==next);
    g_poses.shutdown();
    g_poseStorage=nullptr;
    g_boneCache=nullptr;
    g_origSetupBones=nullptr;
    g_camValid=false;
}

static void checkProjection() {
    auto scene=std::make_unique<HiZState>();
    scene->tris=g_hiz.tris;
    ProjectedRange scalar,part;
    for (int width : {160,256}) {
        scene->w=width;
        scene->h=width==160 ? 92 : 144;
        for (unsigned tail=0;tail<4;++tail) {
            const auto count=std::min(g_hiz.tris.size(),size_t(width==160 ? 1536 : 4096));
            assert(count>tail);
            scene->tris.assign(g_hiz.tris.begin(),g_hiz.tris.begin()+count-tail);
            scene->packTriangles();
            assert(scene->blocks.size()==(scene->tris.size()+3)/4);
            for (int angle=0;angle<180;++angle) {
                scene->mat=view(angle);
                if (angle%3==0) scene->mat.m[3][2]=0.125f;
                ProjectScalar(*scene,scalar,0,1);
                const unsigned slices=1+angle%5;
                size_t offset=0;
                uint64_t pixels=0;
                for (unsigned i=0;i<slices;++i) {
                    ProjectGeometry(*scene,part,i,slices);
                    assert(offset+part.tris.size()<=scalar.tris.size());
                    if (!part.tris.empty())
                        assert(!std::memcmp(scalar.tris.data()+offset,part.tris.data(),
                                            part.tris.size()*sizeof(ScreenTri)));
                    pixels+=part.pixels;
                    offset+=part.tris.size();
                }
                assert(offset==scalar.tris.size() && pixels==scalar.pixels);
            }
        }
    }
    scene->blocks.clear();
    ProjectGeometry(*scene,part,0,1);
    assert(part.tris.size()==scalar.tris.size() && part.pixels==scalar.pixels);
    puts("Scalar/SSE2 equality passed, 1440 views, 1-5 slices, both resolutions, all tails");
}

static bool inGame;
static unsigned pres, shadows;
static bool isInGame(void*) { return inGame; }
static void preRender(void*) { ++pres; }
static void shadowDraw(void*,const void*,int,void*) { ++shadows; }
static int particleDraw(void*,int flags) { return flags; }
static void checkQuality() {
    frame::owner=GetCurrentThreadId();
    g_cfg.preset=TurboPreset::Quality;
    g_cfg.enable_bone_cache=g_cfg.enable_staticprop_cull=g_cfg.enable_hiz_occlusion=true;
    g_cfg.enable_particle_cull=g_cfg.enable_smart_shadows=g_cfg.enable_interp_throttle=true;
    g_cfg.parallel_scene=true;
    assert(ObserveOnly(g_cfg));
    assert(!SmallForPreset({0,0,0},{1,1,1},1e8f,TurboPreset::Quality));
    void* engine[27]{};
    engine[26]=(void*)isInGame;
    void** iface=engine;
    g_pEngineClient=&iface;
    g_origShadowPreRender=preRender;
    g_origComputeShadows=shadowDraw;
    g_origParticleDrawModel=particleDraw;
    inGame=joining=true;
    g_hud.queue_remaining=42;
    Hook_ShadowPreRender(nullptr);
    Hook_ShadowPreRender(nullptr);
    assert(pres==2 && worldFrames==1 && g_hud.in_world && !g_hud.queue_remaining);
    assert(!g_jobPool.WorkerCount() && !g_hiz.needsRaster && !g_boneCache && !g_poseStorage);
    inGame=false;
    Hook_ShadowPreRender(nullptr);
    assert(pres==3 && !g_hud.in_world);
    // Quality entered with the complete set of hooks from a Custom session.
    // Nothing should dereference the dummy renderable or use old depth.
    g_sceneReady=true;
    g_camValid=true;
    g_hiz.needsRaster=g_hiz.frameValid=true;
    assert(!ShouldThrottleClientAnim(&engine));
    assert(!ShouldThrottleSentThink(&engine,false));
    assert(!ShouldThrottleInterpolate(&engine));
    assert(!TryCullDrawModel(&engine,1,true,false));
    assert(Hook_ParticleDrawModel(&engine,1)==1 && g_hiz.needsRaster);
    for (int i=0;i<3;i++) Hook_ComputeShadowTextures(nullptr,nullptr,0,nullptr);
    assert(shadows==3);
    Hook_ShadowPreRender(nullptr);
    assert(!g_camValid && !g_hiz.needsRaster && !g_hiz.frameValid);
    g_cfg.preset=TurboPreset::Custom;
    assert(!ObserveOnly(g_cfg));
    g_camValid=true;
    Hook_ComputeShadowTextures(nullptr,nullptr,0,nullptr);
    Hook_ComputeShadowTextures(nullptr,nullptr,0,nullptr);
    assert(shadows==4);
    g_cfg.enable_smart_shadows=false;
    Hook_ComputeShadowTextures(nullptr,nullptr,0,nullptr);
    assert(shadows==5);
    g_cfg.enable_smart_shadows=true;
    g_camValid=false;
    g_pEngineClient=nullptr;
    g_origShadowPreRender=nullptr;
    g_origComputeShadows=nullptr;
    g_origParticleDrawModel=nullptr;
    printf("quality observer, live switch, worker fallback and Custom controls passed\n");
}

int main(int argc, char** argv) {
    if (argc==3 && !strcmp(argv[1],"engine-image")) {checkEngineImage(argv[2]); return 0;}
    checkQuality();
    checkPoses();
    checkBoneHook();
    frame::Benchmark ab;
    ab.advance(false);
    assert(frame::experiment == -1);
    for(int mode:{0,1,1,0,1,0,0,1,-1,-1}) {
        ab.advance(true);
        assert(frame::experiment == mode);
    }
    frame::Distribution d;
    assert(d.summarize(5)==5 && d.percentile(95)==0);
    d.ms.assign(3960,2.0);
    d.ms.insert(d.ms.end(),40,10.0);
    assert(d.summarize(0)==100 && d.percentile(99)==2 && d.percentile(100)==10);
    void* vt[]{(void*)readFile,nullptr,(void*)openFile,(void*)closeFile,(void*)seekFile};
    void* fs[]{nullptr,vt};
    g_pFileSystem = fs;
    g_hiz.w=256; g_hiz.h=144; g_hiz.mipW=64; g_hiz.mipH=36; g_hiz.maxTris=4096;
    g_hiz.useAVX2=EnginePatch_HasAVX2() && (argc < 4 || !strstr(argv[3], "sse"));
    assert(!LoadBspOccluders(nullptr));
    if (argc < 2 || !LoadBspOccluders(argv[1])) return 2;
    const auto loadedGeneration=g_mapGeneration;
    assert(!LoadBspOccluders("missing-turbo-test.bsp"));
    assert(!g_hiz.mapLoaded && !g_hiz.hasRasterMat && !g_hiz.frameValid && g_hiz.tris.empty());
    assert(g_hiz.loadedMap=="missing-turbo-test.bsp" && g_mapGeneration==loadedGeneration+1);
    ClearScene();
    assert(g_hiz.loadedMap.empty());
    assert(LoadBspOccluders(argv[1]));
    checkProjection();
    auto invalid=view(13);
    invalid.m[2][2]=std::numeric_limits<float>::quiet_NaN();
    RasterizeHiZFrame(invalid);
    assert(!g_hiz.frameValid && !g_camClipRowValid);
    invalid.m[2][2]=std::numeric_limits<float>::infinity();
    assert(!ValidProjection(invalid));
    g_cfg.enable_hiz_occlusion=false;
    g_hiz.invW[0]=7.f;
    RasterizeHiZFrame(view(0));
    assert(g_hiz.frameValid && !g_hiz.hasRasterMat && g_hiz.invW[0]==7.f);
    g_cfg.enable_hiz_occlusion=true;
    RasterizeHiZFrame(view(0));
    assert(g_hiz.frameValid && g_hiz.hasRasterMat && g_hiz.invW[0]!=7.f);
    for (auto token : {"GLASS","wIndOw","bArS","alpha","FOG","GRAte","SKY","leaves","BUSH","mirror"})
        assert(!IsMaterialConservativeOpaque(std::string("walls/")+token+"/test"));
    assert(IsMaterialConservativeOpaque("brick/metal_solid"));
    assert(!IsMaterialConservativeOpaque(""));
    assert(!IsMaterialConservativeOpaque(std::string(1025,'x')));
    unsigned workers = argc > 2 ? unsigned(atoi(argv[2])) : 4;
    if (workers>4) return 3;
    // Optional inter-frame delay, worker mask and caller mask for testing
    // wakeup cost separately from throughput with a warm pool.
    const int delayUs = argc > 4 ? atoi(argv[4]) : 0;
    const auto mask = argc > 5 ? strtoull(argv[5],nullptr,16) : 0;
    const auto callerMask = argc > 6 ? strtoull(argv[6],nullptr,16) : 0;
    if (callerMask && !SetThreadAffinityMask(GetCurrentThread(),callerMask)) return 4;
    HANDLE timer = delayUs > 0 ? CreateWaitableTimerExW(nullptr,nullptr,2,TIMER_ALL_ACCESS) : nullptr;
    if (delayUs > 0 && !timer) return 5;
    const int iterations = timer ? 360 : 1800;
    g_jobPool.Start(workers,mask);
    // Repeat map preparation with permanent workers active.
    auto reference=g_hiz.tris;
    assert(LoadBspOccluders(argv[1]));
    assert(reference.size()==g_hiz.tris.size());
    assert(!memcmp(reference.data(),g_hiz.tris.data(),reference.size()*sizeof(OccluderTri)));
    const char names[]="brick\0MeTaL/GLASS\0skybox\0rock\0missing";
    std::vector<char> blob(names,names+sizeof(names)-1);
    std::vector<int32_t> offsets;
    for(int i=0;i<128;i++)
        for(int offset:{0,6,18,25,30,-1,9999}) offsets.push_back(offset);
    auto materials=ClassifyMaterials(offsets,blob,true);
    assert(materials==ClassifyMaterials(offsets,blob,false));
    for(size_t i=0;i<offsets.size();i++)
        assert(bool(materials[i])==(offsets[i]==0 || offsets[i]==25));

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    frame::enabled=true;
    // Measure submission to full result readiness, including OS wakeups.
    if (argc>3 && !strcmp(argv[3],"depth-ab") && workers==4) {
        frame::Distribution dt[3];
        for (int parallel:{0,1,2,2,1,0}) {
            const auto before=frame::depthRasterSplit.load();
            assert(g_depth.start(parallel!=0,parallel==2));
            for(int i=0;i<1980;++i) {
                g_hiz.hasRasterMat=false;
                g_hiz.mat=view(i%180);
                const auto start=frame::now();
                assert(g_depth.submit(g_hiz,g_hiz.mat,g_mapGeneration,workers));
                while (!g_depth.ready()) {
                    YieldProcessor();
                    assert(frame::now()-start<2*freq.QuadPart);
                }
                if (i>=180) dt[parallel].ms.push_back((frame::now()-start)*1000.0/freq.QuadPart);
                assert(g_depth.consume(g_hiz,g_mapGeneration,workers));
            }
            g_depth.shutdown();
            const auto assisted=frame::depthRasterSplit.load()-before;
            if (parallel!=2) assert(!assisted);
            else printf("assisted raster jobs=%u\n",assisted);
        }
        for(int i=0;i<=2;++i) {
            dt[i].summarize(0);
            printf("adaptive=%d n=%zu ready p50=%.2fus p95=%.2fus\n",i,dt[i].ms.size(),
                   dt[i].percentile(50)*1000,dt[i].percentile(95)*1000);
        }
        g_jobPool.Shutdown();
        return 0;
    }
    ProjectionPolicy policy;
    for (int i=0;i<32;i++) policy.record(policy.choose(),policy.choose()?110:100);
    assert(!policy.choose());
    for (int i=32;i<512;i++) policy.record(false,100);
    for (int i=0;i<32;i++) policy.record(policy.choose(),policy.choose()?55:100);
    assert(policy.choose());
    for (int i=0; i<3; ++i) policy.record(true,300);
    assert(!policy.choose());
    for(int i=0;i<180;i++) {
        auto mat=view(i);
        frame::parallel=0;
        g_hiz.hasRasterMat=false;
        RasterizeHiZFrame(mat);
        auto depth=std::vector<float>(std::begin(g_hiz.invW),std::end(g_hiz.invW));
        auto mip=std::vector<float>(std::begin(g_hiz.mipMin),std::end(g_hiz.mipMin));
        frame::parallel=2;
        g_hiz.hasRasterMat=false;
        RasterizeHiZFrame(mat);
        assert(!memcmp(depth.data(),g_hiz.invW,sizeof(g_hiz.invW)));
        assert(!memcmp(mip.data(),g_hiz.mipMin,sizeof(g_hiz.mipMin)));
        assert(g_projectedCount==workers+1);
        auto before=frame::parallelFrames.load();
        RasterizeHiZFrame(mat);
        assert(frame::parallelFrames.load()==before);
    }
    if (workers>=2) {
        assert(g_depth.start());
        auto waitReady=[](){
            const auto end=GetTickCount64()+2000;
            while(!g_depth.ready()) {assert(GetTickCount64()<end);YieldProcessor();}
        };
        for(int v=0;v<180;++v) {
            auto mat=view(v);
            frame::parallel=0;
            g_hiz.hasRasterMat=false;
            RasterizeHiZFrame(mat);
            std::vector<float> depth(std::begin(g_hiz.invW),std::end(g_hiz.invW));
            std::vector<float> mip(std::begin(g_hiz.mipMin),std::end(g_hiz.mipMin));
            assert(!g_depth.submit(g_hiz,mat,g_mapGeneration,workers));
            g_hiz.hasRasterMat=false;
            assert(g_depth.submit(g_hiz,mat,g_mapGeneration,workers));
            waitReady();
            std::memset(g_hiz.invW,0xAA,sizeof(g_hiz.invW));
            std::memset(g_hiz.mipMin,0xAA,sizeof(g_hiz.mipMin));
            frame::parallel=1;
            const auto before=frame::depthHits.load();
            RasterizeHiZFrame(mat);
            assert(frame::depthHits.load()==before+1);
            assert(!memcmp(depth.data(),g_hiz.invW,sizeof(g_hiz.invW)));
            assert(!memcmp(mip.data(),g_hiz.mipMin,sizeof(g_hiz.mipMin)));
        }
        for (int v=1;v<=32;++v) {
            auto mat=view(v);
            Vec3 lo{-15,-15,0},hi{15,15,72};
            g_models.collect=g_propModels.collect=true;
            for (unsigned i=0;i<128;++i) {
                Vec3 pos{800+float(i),float(i)-70,45};
                TestCandidate(g_models,i,pos,lo,hi);
                TestCandidate(g_propModels,i,pos,lo,hi);
            }
            g_hiz.hasRasterMat=false;
            assert(g_depth.submit(g_hiz,mat,g_mapGeneration,workers));
            // A slot can change even if its key does not.
            TestCandidate(g_models,1,Vec3{900,901,903},lo,hi);
            waitReady();
            ProjectedRange copied,expected;
            g_hiz.mat=mat;
            assert(!g_depth.copyProjection(g_hiz,g_mapGeneration+1,workers,copied));
            assert(g_depth.copyProjection(g_hiz,g_mapGeneration,workers,copied));
            assert(!g_depth.copyProjection(g_hiz,g_mapGeneration,workers,copied));
            ProjectGeometry(g_hiz,expected,0,1);
            assert(copied.pixels==expected.pixels && copied.tris.size()==expected.tris.size());
            if (!copied.tris.empty()) assert(!memcmp(copied.tris.data(),expected.tris.data(),
                copied.tris.size()*sizeof(ScreenTri)));
            auto before=frame::earlyBoxes.load();
            RasterizeHiZFrame(mat);
            assert(frame::earlyBoxes.load()==before+255);
            assert(g_models.items[1].matrixId!=g_models.matrixId);
            for (unsigned i=0;i<128;++i) {
                Vec3 pos{800+float(i),float(i)-70,45};
                bool expectedHidden=IsRenderableOccludedByHiZ_Inner(pos,lo,hi,500000);
                assert(g_propModels.items[i].tested);
                assert(TestCandidate(g_models,i,pos,lo,hi)==expectedHidden);
                assert(TestCandidate(g_propModels,i,pos,lo,hi)==expectedHidden);
                pos.y+=v;
                assert(TestCandidate(g_models,i,pos,lo,hi)==
                    IsRenderableOccludedByHiZ_Inner(pos,lo,hi,500000));
            }
        }
        g_models.clear();
        g_propModels.clear();
        for(int mismatch=0;mismatch<4;++mismatch) {
            g_hiz.hasRasterMat=false;
            auto mat=view(1);
            assert(g_depth.submit(g_hiz,mat,g_mapGeneration,workers));
            waitReady();
            g_hiz.mat=mismatch==0 ? view(2) : mat;
            if(mismatch==1) g_hiz.useAVX2=!g_hiz.useAVX2;
            assert(!g_depth.consume(g_hiz,g_mapGeneration+(mismatch==2),workers+(mismatch==3)));
            if(mismatch==1) g_hiz.useAVX2=!g_hiz.useAVX2;
        }
        assert(g_depth.submit(g_hiz,view(2),g_mapGeneration,workers));
        g_depth.shutdown();
        printf("assisted projections=%u raster=%u\n",frame::depthSplit.load(),frame::depthRasterSplit.load());
        if (workers<4) assert(!frame::depthSplit.load() && !frame::depthRasterSplit.load());
        assert(g_depth.start(false));
        const auto splits=frame::depthSplit.load(), rasterSplits=frame::depthRasterSplit.load();
        for(int v=0;v<12;++v) {
            g_hiz.hasRasterMat=false;
            g_hiz.mat=view(v);
            assert(g_depth.submit(g_hiz,g_hiz.mat,g_mapGeneration,workers));
            waitReady();
            assert(g_depth.consume(g_hiz,g_mapGeneration,workers));
        }
        assert(splits==frame::depthSplit.load() && rasterSplits==frame::depthRasterSplit.load());
        g_depth.shutdown();
        frame::parallel=2;
    }
    unsigned pretested=0;
    for(int v=0;v<50;v++) {
        RasterizeHiZFrame(view(v));
        if(v && workers) {
            assert(g_models.prepared);
            for (unsigned k=0;k<401;k++) {
                const auto& item=g_models.items[k];
                assert(item.matrixId==g_models.matrixId);
                if (item.tested) {
                    assert(item.onScreen && item.hidden==TestModelBox(item.box));
                    ++pretested;
                }
            }
        }
        for(unsigned i=0;i<450;++i) {
            // Repeated handles with changed bounds, moving players and hash collisions.
            Vec3 origin{450+float(i),float(int(i)-225)*3,60};
            if(i%7==0) origin.x+=v*8;
            if(i%5==0) { origin.x+=3500; origin.z+=300; }
            Vec3 lo{-15,-15,0},hi{15,15,72};
            if(i%11==0) hi.z+=v;
            ProjectedBox a{}, b{};
            bool actual=TestCandidate(g_models,i%401,origin,lo,hi);
            assert(actual==TestCandidate(g_models,i%401,origin,lo,hi));
            assert(actual==IsRenderableOccludedByHiZ_Inner(origin,lo,hi,500000));
            bool hit=g_models.lookup(i%401,origin,lo,hi,a);
            bool expected=ProjectModelBox(origin,lo,hi,b);
            assert(hit==expected);
            if(hit) assert(!memcmp(&a,&b,sizeof(a)));
            assert((hit && TestModelBox(a))==IsRenderableOccludedByHiZ_Inner(origin,lo,hi,500000));
        }
    }
    if(workers) assert(pretested>0);
    g_models.clear();
    assert(!g_models.size && !g_models.prepared);
    for (size_t n : {0u, 1u, 511u, 512u, 513u, 1024u, 1031u, 4096u}) {
        const auto caller=GetCurrentThreadId();
        auto snapshot=[&](size_t lo, size_t hi) {
            assert(GetCurrentThreadId()==caller);
            for(size_t i=lo;i<hi;i++) {
                float x=float(i)*3;
                g_filteredStaticProps[i]=i%9 ? reinterpret_cast<void*>(1+i%251) : nullptr;
                g_spWork[i]={{x,30,0},{-4,-4,-4},{4,4,4},i%9?x*x:-1.0f};
            }
        };
        for (bool depth : {false,true}) {
            g_spJobDoHiZ=depth;
            g_spWork.resize(n);
            g_filteredStaticProps.resize(n);
            snapshot(0,n);
            std::vector<void*> expected;
            size_t culled=0;
            for(size_t i=0;i<n;++i) {
                const auto& it=g_spWork[i];
                if (!g_filteredStaticProps[i]) continue;
                if (SmallForPreset(it.bmin,it.bmax,it.distSq,g_cfg.preset) ||
                    (depth && IsRenderableOccludedByHiZ_Inner(it.org,it.bmin,it.bmax,it.distSq))) ++culled;
                else expected.push_back(g_filteredStaticProps[i]);
            }
            for(int repeat=0;repeat<50;repeat++) {
                auto rejected=g_jobPool.PrepareProps(n,repeat%2,snapshot);
                assert(expected==g_filteredStaticProps && rejected==culled);
            }
        }
    }
    // Mix rapid submissions with cold starts. Every range must execute
    // exactly once, even when a worker misses several generations.
    for(unsigned run=0;run<3000;run++) {
        std::atomic<unsigned> seen{0};
        if(run%500==0) Sleep(2);
        RunMapTask(true,[&](unsigned slice,unsigned total) {
            assert(total==workers+1 && slice<total);
            assert((seen.fetch_or(1u<<slice)&(1u<<slice))==0);
        });
        assert(seen.load()==(1u<<(workers+1))-1);
    }
    profileProps=argc>3 && !strcmp(argv[3],"check-props");
    checkPropHook();
    if (argc>3 && !strncmp(argv[3],"check",5)) {
        g_jobPool.Shutdown();
        printf("scene checks passed workers=%u\n",workers);
        return 0;
    }
    for (int mode : {0,2,1}) {
        frame::parallel=mode;
        frame::parallelFrames=0;
        frame::bandFrames=0;
        for(auto& t : frame::totals) t=0;
        d.ms.clear();
        size_t active=0;
        for (int i=0;i<iterations;++i) {
            if (timer) {
                LARGE_INTEGER period;
                period.QuadPart = -10LL * delayUs;
                assert(SetWaitableTimer(timer,&period,0,nullptr,nullptr,FALSE));
                assert(WaitForSingleObject(timer,2000)==WAIT_OBJECT_0);
            }
            auto mat = view(i%180);
            auto start=frame::now();
            RasterizeHiZFrame(mat);
            d.ms.push_back((frame::now()-start)*1000.0/freq.QuadPart);
            assert(g_hiz.frameValid);
            if(i<180) for (float z:g_hiz.invW) active+=z>0;
        }
        assert(active>0);
        d.summarize(0);
        printf("tris=%zu workers=%u avx=%d pixels=%zu p50=%.2fus p95=%.2fus project=%.2fus join=%.2fus\n",
            g_hiz.tris.size(),workers,g_hiz.useAVX2,active,d.percentile(50)*1000,d.percentile(95)*1000,
            frame::totals[frame::Project].load()*1e6/freq.QuadPart/iterations,
            frame::totals[frame::Join].load()*1e6/freq.QuadPart/iterations);
        printf("mode=%d parallel frames=%u bands=%u p99=%.2fus p99.9=%.2fus max=%.2fus\n",
            mode,frame::parallelFrames.load(),frame::bandFrames.load(),d.percentile(99)*1000,
            d.ms[(d.ms.size()*999+999)/1000-1]*1000,d.ms.back()*1000);
    }
    if (timer) CloseHandle(timer);
    g_jobPool.Shutdown();
}
