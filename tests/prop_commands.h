#pragma once
#include <array>
// A local PE file is only ever read as data. No game code runs in this test.
static void checkEngineImage(const char* path) {
    auto file=std::fopen(path,"rb");
    assert(file);
    IMAGE_DOS_HEADER dos{};
    IMAGE_NT_HEADERS64 nt{};
    assert(fread(&dos,sizeof(dos),1,file)==1 && dos.e_magic==IMAGE_DOS_SIGNATURE);
    assert(!fseek(file,dos.e_lfanew,SEEK_SET));
    assert(fread(&nt,sizeof(nt),1,file)==1 && nt.Signature==IMAGE_NT_SIGNATURE);
    assert(nt.OptionalHeader.SizeOfImage==0xe34000);
    std::vector<IMAGE_SECTION_HEADER> sections(nt.FileHeader.NumberOfSections);
    assert(fread(sections.data(),sizeof(IMAGE_SECTION_HEADER),sections.size(),file)==sections.size());
    std::vector<uint8_t> image(nt.OptionalHeader.SizeOfImage);
    auto p=image.data();
    assert(dos.e_lfanew>0 && size_t(dos.e_lfanew)+sizeof(nt)<image.size());
    memcpy(p,&dos,sizeof(dos));
    memcpy(p+dos.e_lfanew,&nt,sizeof(nt));
    for (const auto& sec:sections) {
        if (!sec.SizeOfRawData) continue;
        assert(uint64_t(sec.VirtualAddress)+sec.SizeOfRawData<=image.size());
        assert(!fseek(file,sec.PointerToRawData,SEEK_SET));
        assert(fread(p+sec.VirtualAddress,1,sec.SizeOfRawData,file)==sec.SizeOfRawData);
    }
    fclose(file);
    for (auto off:{0x4d8080,0x3cc3b0+22*8,0x3ef3b0+8,0x3ef3b0+20*8}) {
        auto value=propdraw::field<uintptr_t>(p,off);
        assert(value>=nt.OptionalHeader.ImageBase && value-nt.OptionalHeader.ImageBase<image.size());
        value=value-nt.OptionalHeader.ImageBase+uintptr_t(p);
        memcpy(p+off,&value,sizeof(value));
    }
    propdraw::Backend b;
    auto verify=[&]{return b.bind(reinterpret_cast<HMODULE>(p),p+0x4d8080,p+0x2228c0);};
    assert(verify());
    for (auto off:{0x2228c0,0x222e10,0x224b10,0x223ca0,0x223d10,0x105030,0x3cc3b0+22*8}) {
        p[off]^=1;
        assert(!verify() && !b.image && !b.submit);
        p[off]^=1;
    }
    puts("Native model array ABI and mismatches passed");
}

static bool hwSupported=true;
static int level(void*) {return 95;}
static bool support(void*) {return hwSupported;}
static unsigned fastCalls;
static void submitArray(void*,propdraw::Command* list,int count,bool shadow) {
    assert(!shadow && GetCurrentThreadId()==owner && !fastCalls++);
    for (int i=0;i<count;i++) {
        const auto& c=list[i];
        const auto p=c.renderable;
        const auto id=c.model-0x10000;
        assert(c.transform==p+96 && c.lightingOrigin==p+220);
        assert(c.skin==uint8_t(id*13) && c.instance==uint16_t(65535-id));
        assert(!c.padding);
        submitted.push_back(reinterpret_cast<void*>(p));
    }
}
struct TestProp {
    void** table;
    uintptr_t pad;
    Vec3 pos;
    uint8_t gap[12];
    uintptr_t model;
    uint16_t unused,instance;
    uint8_t more[2],skin;
    uint8_t gap2[17];
    Vec3 lo{-3,-2,-1}, hi{3,2,1};
    uint8_t tail[160];
};
static_assert(offsetof(TestProp,model)==40 && offsetof(TestProp,instance)==50 && offsetof(TestProp,skin)==54);
static_assert(offsetof(TestProp,pos)==16 && offsetof(TestProp,lo)==72 && offsetof(TestProp,hi)==84);
static const Vec3& testOrigin(void* p) {
    assert(GetCurrentThreadId()==owner);
    return static_cast<TestProp*>(p)->pos;
}
static bool profileProps=false;
static uintptr_t receipt=0;
static void measureSubmit(void*,propdraw::Command* list,int n,bool) {
    uintptr_t value=0;
    for(int i=0;i<n;++i) value=value*33+list[i].model+list[i].instance+list[i].skin+list[i].renderable;
    receipt=value;
}
static propdraw::Draw volatile sink=measureSubmit;
// Simulate the reference fixed-size array setup. This does not execute
// engine code or measure the material renderer or the time to Present.
static void referenceSetup(void*,void** handles,int n,bool shadow,bool) {
    propdraw::Command array[2048];
    for(auto& c:array) c={0,0,0,0,0,0xffff,0};
    for(int i=0;i<n;++i) {
        auto* x=static_cast<TestProp*>(handles[i]);
        auto v=uintptr_t(x);
        array[i]={v+96,x->model,v,v+220,x->skin,x->instance,0};
    }
    sink(nullptr,array,n,shadow);
}
static void checkNativeProps() {
    std::vector<uint8_t> image(0xe34000);
    auto p=image.data();
    auto put=[&](size_t offset,auto value) {memcpy(p+offset,&value,sizeof(value));};
    void* vt[21]{};
    vt[1]=(void*)testOrigin;
    vt[20]=(void*)propBounds;
    void* hw[43]{};
    hw[32]=(void*)level;
    hw[41]=hw[42]=(void*)support;
    void** h=hw;
    put(0xdbd1a0,&h);
    put(0x398c58,p+0x100);
    put(0x4d8078,p+0x4d8080);
    put(0x4d8080,p+0x3cc3b0);
    put(0x3cc3b0+22*8,submitArray);
    put(0xd9bdc0,p+0x2000);
    put(0x2038,p+0x2100);
    for (auto off:{0xd9ba68,0xd9bae8,0x7e4d08,0x7e2548,0x7e2448}) put(off,p+0x2200);
    put(0xd9bd68,p+0x2300);
    put(0xd9bb68,p+0x2300);
    put(0x2358,1);
    put(0xd9bbe8,p+0x2400);
    put(0x2458,-1);
    g_propBackend={p,p+0x4d8080,vt,submitArray};
    assert(g_propBackend.eligible(1));
    std::vector<TestProp> props(2049);
    std::vector<void*> handles;
    for (unsigned i=0;i<props.size();++i) {
        auto& x=props[i];
        x.table=vt;
        x.pos={i%3==0 ? 30000.f : 100.f,0,0};
        x.model=0x10000+i;
        x.skin=uint8_t(i*13);
        x.instance=uint16_t(65535-i);
        handles.push_back(&x);
    }
    auto run=[&](int n,bool expected,bool shadow=false,bool wire=false) {
        fastCalls=calls=0;
        submitted.clear();
        Hook_DrawStaticProps(nullptr,handles.data(),n,shadow,wire);
        assert(fastCalls==unsigned(expected) && calls+fastCalls==1);
        assert(!g_propBatch.active);
        if (expected)
            for (auto ptr:submitted) {
                const auto& x=*static_cast<TestProp*>(ptr);
                assert(x.model-0x10000==size_t(&x-props.data()));
            }
        return submitted;
    };
    frame::parallel=2;
    for (int n:{2,37,128,317,511,512,513,1024,1593,2048,2049}) {
        g_cfg.native_prop_commands=false;
        auto baseline=run(n,false);
        g_cfg.native_prop_commands=true;
        for (bool pipeline:{false,true}) {
            frame::pipeline=pipeline;
            assert(run(n,n<=2048)==baseline);
        }
    }
    run(128,false,true);
    run(128,false,false,true);
    hwSupported=false; run(128,false); hwSupported=true;
    put(0x2258,1); run(128,false); put(0x2258,0);
    put(0x2278,"override"); run(128,false); put(0x2278,uintptr_t(0));
    put(0x110c,1); run(128,false); put(0x110c,0);
    put(0xd9bdb1,uint8_t(1)); run(128,false); put(0xd9bdb1,uint8_t(0));
    props[1].model=0; run(1024,false); props[1].model=0x10001;
    void* other[21]{};
    memcpy(other,vt,sizeof(vt));
    props[2].table=other; run(128,false); props[2].table=vt;
    run(128,true);
    if (g_jobPool.WorkerCount()>=2) {
        frame::parallel=1;
        assert(g_depth.start());
        for (unsigned n:{32,128,397,512}) {
            for (unsigned i=4;i<n;i+=4)
                props[i].pos={float(435+i*2),float(int(i)-120),50.f};
            camera=view(int(n%29));
            g_hiz.needsRaster=true;
            ++g_renderFrame;
            g_cfg.native_prop_commands=false;
            auto baseline=run(n,false);
            g_cfg.native_prop_commands=true;
            assert(run(n,true)==baseline);
            g_hiz.hasRasterMat=false;
            const auto workers=g_jobPool.WorkerCount();
            assert(g_depth.submit(g_hiz,camera,g_mapGeneration,workers));
            const auto end=GetTickCount64()+2000;
            while(!g_depth.ready()) { assert(GetTickCount64()<end); YieldProcessor(); }
            const auto depthHits=frame::depthHits.load();
            RasterizeHiZFrame(camera);
            assert(g_hiz.hasRasterMat && frame::depthHits.load()==depthHits+1);
            ++g_renderFrame;
            auto before=frame::packetHits.load();
            assert(run(n,true)==baseline && frame::packetHits.load()==before+1);
            // A changed slot, ordering or camera must force a fresh draw.
            props[1].pos.y+=1;
            assert(run(n,true)==baseline && frame::packetHits.load()==before+1);
            props[1].pos.y-=1;
            std::swap(handles[1],handles[2]);
            run(n,true);
            std::swap(handles[1],handles[2]);
            ++g_camOrigin.x;
            run(n,true);
            --g_camOrigin.x;
            assert(frame::packetHits.load()==before+1);
            ++g_renderFrame;
            assert(run(n,true)==baseline);
            auto* packet=g_depth.remember(handles.data(),n,g_renderFrame);
            assert(packet && !g_depth.commands(*packet,g_hiz,g_mapGeneration+1,workers));
            assert(g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
            const auto previous=g_hiz.mat;
            g_hiz.mat=view(73);
            assert(!g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
            g_hiz.mat=previous;
            const auto preset=g_cfg.preset;
            g_cfg.preset=preset==TurboPreset::Quality ? TurboPreset::Balanced : TurboPreset::Quality;
            assert(!g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
            g_cfg.preset=preset;
            assert(g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
            ++packet->items[2].material.skin;
            assert(!g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
            --packet->items[2].material.skin;
            ++packet->items[2].hi.z;
            assert(!g_depth.commands(*packet,g_hiz,g_mapGeneration,workers));
        }
        if (profileProps) {
            LARGE_INTEGER freq{};
            QueryPerformanceFrequency(&freq);
            g_propBackend.submit=measureSubmit;
            put(0x3cc3b0+22*8,measureSubmit);
            g_origDrawStaticProps=referenceSetup;
            for(int n:{32,128,397,512}) {
                ++g_renderFrame;
                Hook_DrawStaticProps(nullptr,handles.data(),n,false,false);
                g_hiz.hasRasterMat=false;
                assert(g_depth.submit(g_hiz,camera,g_mapGeneration,g_jobPool.WorkerCount()));
                const auto end=GetTickCount64()+2000;
                while(!g_depth.ready()) { assert(GetTickCount64()<end); YieldProcessor(); }
                const auto depthHits=frame::depthHits.load();
                RasterizeHiZFrame(camera);
                assert(g_hiz.hasRasterMat && frame::depthHits.load()==depthHits+1);
                frame::Distribution dt[2];
                uintptr_t expected=0;
                const auto hits=frame::packetHits.load();
                for(int fast:{0,1,1,0}) {
                    g_cfg.native_prop_commands=fast;
                    for (int frame=0;frame<2000;++frame) {
                        ++g_renderFrame;
                        auto t=frame::now();
                        Hook_DrawStaticProps(nullptr,handles.data(),n,false,false);
                        auto elapsed=frame::now()-t;
                        if (!expected) expected=receipt;
                        assert(receipt==expected);
                        if(frame>=200) dt[fast].ms.push_back(elapsed*1000.0/freq.QuadPart);
                    }
                }
                assert(frame::packetHits.load()==hits+4000);
                for(int fast:{0,1}) {
                    dt[fast].summarize(0);
                    printf("props=%d cached=%d p50=%.2fus p95=%.2fus\n",n,fast,dt[fast].percentile(50)*1000,dt[fast].percentile(95)*1000);
                }
                g_cfg.native_prop_commands=true;
            }
            g_origDrawStaticProps=submitProps;
        }
        g_depth.shutdown();
    }
    g_propBackend={};
}
