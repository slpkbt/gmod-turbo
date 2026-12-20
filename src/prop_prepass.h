#pragma once
// One bank belongs to the render owner and the other to the depth job.
// Only numbers cross the handoff. Neither bank owns any Source object.
struct PropPrepass {
    struct Input {
        uintptr_t id;
        propdraw::Snapshot material;
        Vec3 origin,lo,hi;
        static Input read(void* p) {
            return {uintptr_t(p),propdraw::capture(p),propdraw::field<Vec3>(p,0x10),
                    propdraw::field<Vec3>(p,0x48),propdraw::field<Vec3>(p,0x54)};
        }
        bool equal(const Input& o) const {
            return id==o.id && material.model==o.material.model &&
                material.instance==o.material.instance && material.skin==o.material.skin &&
                !memcmp(&origin,&o.origin,sizeof(Vec3)) &&
                !memcmp(&lo,&o.lo,sizeof(Vec3)) && !memcmp(&hi,&o.hi,sizeof(Vec3));
        }
    };
    struct Packet {
        Input items[512];
        alignas(16) propdraw::Command output[512];
        unsigned count=0,visible=0;
        bool same(const Packet& other) const {
            if (count!=other.count) return false;
            for (unsigned i=0;i<count;++i) if (!items[i].equal(other.items[i])) return false;
            return true;
        }
        void build(const HiZState& depth,const Vec3& camera,TurboPreset preset) {
            visible=0;
            for (unsigned i=0;i<count;++i) {
                const auto& s=items[i];
                const float dx=s.origin.x-camera.x,dy=s.origin.y-camera.y,dz=s.origin.z-camera.z;
                const float dist=dx*dx+dy*dy+dz*dz;
                if (dist>=kNearSq) {
                    ProjectedBox box{};
                    if (SmallForPreset(s.lo,s.hi,dist,preset) ||
                        (ProjectModelBox(s.origin,s.lo,s.hi,box,depth) && TestModelBox(box,depth))) continue;
                }
                output[visible++]=propdraw::pack(s.id,s.material);
            }
        }
    };
    // Four opaque static groups in the current Win64 client. Additional
    // groups or split lists keep their normal synchronous path.
    Packet packets[4];
    unsigned size=0;
    uint64_t pass=0;
    Vec3 camera{};
    TurboPreset preset{};
    Packet* capture(void** handles,unsigned n,uint64_t frame) {
        if (frame!=pass) { size=0; pass=frame; }
        if (size==4 || n<32 || n>512) return nullptr;
        auto& packet=packets[size];
        for (unsigned i=0;i<n;++i) {
            packet.items[i]=Input::read(handles[i]);
            if (!packet.items[i].material.model) return nullptr;
        }
        packet.count=n;
        ++size;
        return &packet;
    }
    void build(const HiZState& view) {
        for (unsigned i=0;i<size;++i) packets[i].build(view,camera,preset);
    }
    Packet* find(const Packet& current,const Vec3& eye,TurboPreset quality) {
        if (quality!=preset || memcmp(&camera,&eye,sizeof(eye))) return nullptr;
        for (unsigned i=0;i<size;++i) if (packets[i].same(current)) return &packets[i];
        return nullptr;
    }
};
