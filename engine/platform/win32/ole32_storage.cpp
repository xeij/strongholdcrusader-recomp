// ole32 structured storage, read-only: StgOpenStorage opens a compound file
// (the Compound File Binary format: Stronghold 2's .gdp head models) as
// IStorage, whose streams read as IStream. Nothing is written: creating or
// changing elements fails with STG_E_ACCESSDENIED, StgCreateDocfile too.
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>

#include "com.h"
#include "win32.h"

namespace scimitar::win32 {

namespace {

constexpr uint32_t STG_E_FILENOTFOUND = 0x80030002u, STG_E_ACCESSDENIED = 0x80030005u,
                   STG_E_INVALIDHEADER = 0x800300fbu, STG_E_INVALIDFUNCTION = 0x80030001u, S_FALSE = 1;
constexpr uint32_t kEnd = 0xfffffffeu, kFree = 0xffffffffu;

struct Entry {
    std::u16string name;
    uint8_t type = 0;  // 1 storage, 2 stream, 5 root
    uint32_t left = kFree, right = kFree, child = kFree;
    uint8_t clsid[16] = {};
    uint32_t state = 0, start = 0;
    uint64_t size = 0, ctime = 0, mtime = 0;
};

struct CompoundFile {
    std::vector<uint8_t> data;
    uint32_t sector = 512, mini_cutoff = 4096;
    std::vector<uint32_t> fat, minifat;
    std::vector<Entry> dir;
    std::vector<uint8_t> ministream;

    uint32_t u32(size_t at) const { return at + 4 <= data.size() ? data[at] | data[at + 1] << 8 | data[at + 2] << 16 | (uint32_t)data[at + 3] << 24 : kEnd; }
    size_t offset(uint32_t s) const { return (size_t)(s + 1) * sector; }
    // A chain's bytes: regular sectors through the FAT, or 64-byte ones of
    // the mini stream through the mini FAT.
    std::vector<uint8_t> chain(uint32_t s, uint64_t size, bool mini) const {
        std::vector<uint8_t> out;
        const uint32_t unit = mini ? 64 : sector;
        const auto& table = mini ? minifat : fat;
        for (size_t guard = 0; s < kEnd - 4 && out.size() < size && guard < (1u << 24); guard++) {
            const uint8_t* p = nullptr;
            if (mini) {
                if ((size_t)s * 64 + 64 <= ministream.size()) p = &ministream[(size_t)s * 64];
            } else if (offset(s) + sector <= data.size()) {
                p = &data[offset(s)];
            }
            if (!p) break;
            out.insert(out.end(), p, p + unit);
            if (s >= table.size()) break;
            s = table[s];
        }
        if (out.size() > size) out.resize(size);
        return out;
    }
    std::vector<uint32_t> words(const std::vector<uint8_t>& b) const {
        std::vector<uint32_t> w(b.size() / 4);
        std::memcpy(w.data(), b.data(), w.size() * 4);
        return w;
    }
    bool load() {
        static const uint8_t kSig[8] = {0xd0, 0xcf, 0x11, 0xe0, 0xa1, 0xb1, 0x1a, 0xe1};
        if (data.size() < 512 || std::memcmp(data.data(), kSig, 8) != 0) return false;
        sector = 1u << (data[0x1e] | data[0x1f] << 8);
        if (sector != 512 && sector != 4096) return false;
        mini_cutoff = u32(0x38);
        // FAT sectors: 109 in the header, the rest in the DIFAT chain.
        std::vector<uint32_t> fat_sectors;
        for (int k = 0; k < 109; k++) fat_sectors.push_back(u32(0x4c + 4 * k));
        for (uint32_t s = u32(0x44), n = 0; s < kEnd - 4 && n < u32(0x48); n++) {
            for (uint32_t k = 0; k + 1 < sector / 4; k++) fat_sectors.push_back(u32(offset(s) + 4 * k));
            s = u32(offset(s) + sector - 4);
        }
        for (uint32_t s : fat_sectors) {
            if (s >= kEnd - 4 || offset(s) + sector > data.size()) continue;
            for (uint32_t k = 0; k < sector / 4; k++) fat.push_back(u32(offset(s) + 4 * k));
        }
        const std::vector<uint8_t> d = chain(u32(0x30), UINT64_MAX, false);
        for (size_t at = 0; at + 128 <= d.size(); at += 128) {
            Entry e;
            const size_t len = std::min<size_t>(d[at + 0x40] | d[at + 0x41] << 8, 64);
            for (size_t k = 0; k + 2 <= len && (d[at + k] | d[at + k + 1]); k += 2)
                e.name += (char16_t)(d[at + k] | d[at + k + 1] << 8);
            e.type = d[at + 0x42];
            auto w = [&](size_t o) { return (uint32_t)d[at + o] | d[at + o + 1] << 8 | d[at + o + 2] << 16 | (uint32_t)d[at + o + 3] << 24; };
            e.left = w(0x44), e.right = w(0x48), e.child = w(0x4c);
            std::memcpy(e.clsid, &d[at + 0x50], 16);
            e.state = w(0x60);
            e.ctime = w(0x64) | (uint64_t)w(0x68) << 32, e.mtime = w(0x6c) | (uint64_t)w(0x70) << 32;
            e.start = w(0x74);
            e.size = w(0x78) | (sector == 512 ? 0 : (uint64_t)w(0x7c) << 32);
            dir.push_back(e);
        }
        if (dir.empty() || dir[0].type != 5) return false;
        minifat = words(chain(u32(0x3c), (uint64_t)u32(0x40) * sector, false));
        ministream = chain(dir[0].start, dir[0].size, false);
        return true;
    }
    std::vector<uint8_t> stream(uint32_t e) const {
        const Entry& x = dir[e];
        return chain(x.start, x.size, x.size < mini_cutoff);
    }
    // A storage's elements: its child's tree, in order.
    std::vector<uint32_t> children(uint32_t storage) const {
        std::vector<uint32_t> out, todo;
        uint32_t n = dir[storage].child;
        while ((n < dir.size() || !todo.empty()) && out.size() < dir.size()) {
            while (n < dir.size() && todo.size() < dir.size()) todo.push_back(n), n = dir[n].left;
            if (todo.empty()) break;
            n = todo.back(), todo.pop_back();
            if (dir[n].type) out.push_back(n);
            n = dir[n].right;
        }
        return out;
    }
    static bool same(const std::u16string& a, const std::u16string& b) {
        if (a.size() != b.size()) return false;
        for (size_t k = 0; k < a.size(); k++) {
            char16_t x = a[k], y = b[k];
            if (x >= 'a' && x <= 'z') x -= 32;
            if (y >= 'a' && y <= 'z') y -= 32;
            if (x != y) return false;
        }
        return true;
    }
    uint32_t find(uint32_t storage, const std::u16string& name) const {
        for (uint32_t k : children(storage))
            if (same(dir[k].name, name)) return k;
        return kFree;
    }
};

struct Storage : com::Native {
    std::shared_ptr<CompoundFile> cf;
    uint32_t entry = 0;
};
struct Stream : com::Native {
    std::shared_ptr<CompoundFile> cf;
    uint32_t entry = 0;
    std::vector<uint8_t> bytes;
    uint64_t pos = 0;
};
struct Enum : com::Native {
    std::shared_ptr<CompoundFile> cf;
    std::vector<uint32_t> items;
    size_t pos = 0;
};

uint32_t g_vt_storage = 0, g_vt_stream = 0, g_vt_enum = 0;
void make_vtables();

uint32_t new_storage(std::shared_ptr<CompoundFile> cf, uint32_t entry) {
    auto* s = new Storage;
    s->cf = std::move(cf), s->entry = entry;
    return com::create(g_vt_storage, s);
}

// STATSTG (72 bytes): name (CoTaskMem, unless STATFLAG_NONAME), type, size,
// times, mode, locks, CLSID, state bits.
void put_stat(uint32_t out, const Entry& e, uint32_t flag, uint64_t size) {
    std::memset(gptr(out), 0, 72);
    if (!(flag & 1)) {
        const uint32_t name = galloc(2 * (uint32_t)e.name.size() + 2);
        put_wstr(name, (uint32_t)e.name.size() + 1, e.name);
        wr(out, name);
    }
    wr(out + 4, e.type == 2 ? 2 : 1);  // STGTY_STREAM / STGTY_STORAGE
    wr(out + 8, (uint32_t)size), wr(out + 12, (uint32_t)(size >> 32));
    wr(out + 16, (uint32_t)e.mtime), wr(out + 20, (uint32_t)(e.mtime >> 32));
    wr(out + 24, (uint32_t)e.ctime), wr(out + 28, (uint32_t)(e.ctime >> 32));
    std::memcpy(gptr(out + 48), e.clsid, 16);
    wr(out + 64, e.state);
}

// ---- IStorage ----
void st_OpenStream(Context& c) {  // (name, reserved, mode, reserved, IStream**)
    Storage* s = com::as<Storage>(arg(c, 0));
    const uint32_t k = s->cf->find(s->entry, gwstr(arg(c, 1)));
    if (k == kFree || s->cf->dir[k].type != 2) return ret(c, STG_E_FILENOTFOUND, 6);
    auto* st = new Stream;
    st->cf = s->cf, st->entry = k, st->bytes = s->cf->stream(k);
    wr(arg(c, 5), com::create(g_vt_stream, st));
    ret(c, com::S_OK, 6);
}
void st_OpenStorage(Context& c) {  // (name, priority, mode, exclude, reserved, IStorage**)
    Storage* s = com::as<Storage>(arg(c, 0));
    const uint32_t k = s->cf->find(s->entry, gwstr(arg(c, 1)));
    if (k == kFree || s->cf->dir[k].type != 1) return ret(c, STG_E_FILENOTFOUND, 7);
    wr(arg(c, 6), new_storage(s->cf, k));
    ret(c, com::S_OK, 7);
}
void st_EnumElements(Context& c) {  // (reserved, reserved, reserved, IEnumSTATSTG**)
    Storage* s = com::as<Storage>(arg(c, 0));
    auto* e = new Enum;
    e->cf = s->cf, e->items = s->cf->children(s->entry);
    wr(arg(c, 4), com::create(g_vt_enum, e));
    ret(c, com::S_OK, 5);
}
void st_Stat(Context& c) {
    Storage* s = com::as<Storage>(arg(c, 0));
    put_stat(arg(c, 1), s->cf->dir[s->entry], arg(c, 2), 0);
    ret(c, com::S_OK, 3);
}
template <int N> void denied(Context& c) { ret(c, STG_E_ACCESSDENIED, N); }
template <int N> void ok(Context& c) { ret(c, com::S_OK, N); }

// ---- IStream ----
void sm_Read(Context& c) {  // (buffer, bytes, read*)
    Stream* s = com::as<Stream>(arg(c, 0));
    const uint64_t left = s->pos < s->bytes.size() ? s->bytes.size() - s->pos : 0;
    const uint32_t n = (uint32_t)std::min<uint64_t>(arg(c, 2), left);
    if (n) std::memcpy(gptr(arg(c, 1)), s->bytes.data() + s->pos, n);
    s->pos += n;
    if (arg(c, 3)) wr(arg(c, 3), n);
    ret(c, n == arg(c, 2) ? com::S_OK : S_FALSE, 4);
}
void sm_Seek(Context& c) {  // (move lo, move hi, origin, new position*)
    Stream* s = com::as<Stream>(arg(c, 0));
    const int64_t move = (int64_t)((uint64_t)arg(c, 2) << 32 | arg(c, 1));
    const uint32_t origin = arg(c, 3);
    const int64_t base = origin == 0 ? 0 : origin == 1 ? (int64_t)s->pos : (int64_t)s->bytes.size();
    if (origin > 2 || base + move < 0) return ret(c, STG_E_INVALIDFUNCTION, 5);
    s->pos = (uint64_t)(base + move);
    if (arg(c, 4)) wr(arg(c, 4), (uint32_t)s->pos), wr(arg(c, 4) + 4, (uint32_t)(s->pos >> 32));
    ret(c, com::S_OK, 5);
}
void sm_Stat(Context& c) {
    Stream* s = com::as<Stream>(arg(c, 0));
    put_stat(arg(c, 1), s->cf->dir[s->entry], arg(c, 2), s->bytes.size());
    ret(c, com::S_OK, 3);
}
void sm_Clone(Context& c) {
    Stream* s = com::as<Stream>(arg(c, 0));
    auto* t = new Stream(*s);
    t->refs = 1;
    wr(arg(c, 1), com::create(g_vt_stream, t));
    ret(c, com::S_OK, 2);
}

// ---- IEnumSTATSTG ----
void en_Next(Context& c) {  // (count, STATSTG*, fetched*)
    Enum* e = com::as<Enum>(arg(c, 0));
    uint32_t n = 0;
    for (; n < arg(c, 1) && e->pos < e->items.size(); n++, e->pos++) {
        const Entry& x = e->cf->dir[e->items[e->pos]];
        put_stat(arg(c, 2) + 72 * n, x, 0, x.type == 2 ? x.size : 0);
    }
    if (arg(c, 3)) wr(arg(c, 3), n);
    ret(c, n == arg(c, 1) ? com::S_OK : S_FALSE, 4);
}
void en_Skip(Context& c) {
    Enum* e = com::as<Enum>(arg(c, 0));
    e->pos = std::min(e->items.size(), e->pos + arg(c, 1));
    ret(c, e->pos < e->items.size() ? com::S_OK : S_FALSE, 2);
}
void en_Reset(Context& c) {
    com::as<Enum>(arg(c, 0))->pos = 0;
    ret(c, com::S_OK, 1);
}

#define M(n, f) {n, f}
void make_vtables() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::vector<com::Method> unk = {M("QueryInterface", com::QueryInterface), M("AddRef", com::AddRef),
                                              M("Release", com::Release)};
        auto with = [&](std::vector<com::Method> rest) {
            std::vector<com::Method> v = unk;
            v.insert(v.end(), rest.begin(), rest.end());
            return v;
        };
        g_vt_storage = com::make_vtable(
            "IStorage", with({M("CreateStream", denied<6>), M("OpenStream", st_OpenStream),
                              M("CreateStorage", denied<6>), M("OpenStorage", st_OpenStorage),
                              M("CopyTo", denied<5>), M("MoveElementTo", denied<5>), M("Commit", ok<2>),
                              M("Revert", ok<1>), M("EnumElements", st_EnumElements),
                              M("DestroyElement", denied<2>), M("RenameElement", denied<3>),
                              M("SetElementTimes", denied<5>), M("SetClass", denied<2>),
                              M("SetStateBits", denied<3>), M("Stat", st_Stat)}));
        g_vt_stream = com::make_vtable(
            "IStream", with({M("Read", sm_Read), M("Write", denied<4>), M("Seek", sm_Seek),
                             M("SetSize", denied<3>), M("CopyTo", {}), M("Commit", ok<2>), M("Revert", ok<1>),
                             M("LockRegion", ok<6>), M("UnlockRegion", ok<6>), M("Stat", sm_Stat),
                             M("Clone", sm_Clone)}));
        g_vt_enum = com::make_vtable("IEnumSTATSTG", with({M("Next", en_Next), M("Skip", en_Skip),
                                                            M("Reset", en_Reset), M("Clone", {})}));
    });
}
#undef M

}  // namespace
}  // namespace scimitar::win32

namespace scimitar::imports {
using namespace scimitar::win32;

// HRESULT StgOpenStorage(name, priority, mode, exclude, reserved, IStorage**)
W32(ole32, StgOpenStorage) {
    make_vtables();
    const std::string path = host_path(utf8(gwstr(arg(c, 0))));
    trace("StgOpenStorage(%s)", path.c_str());
    std::ifstream f(path, std::ios::binary);
    if (!f) return ret(c, STG_E_FILENOTFOUND, 6);
    auto cf = std::make_shared<CompoundFile>();
    cf->data.assign(std::istreambuf_iterator<char>(f), {});
    if (!cf->load()) return ret(c, STG_E_INVALIDHEADER, 6);
    wr(arg(c, 5), new_storage(cf, 0));
    ret(c, com::S_OK, 6);
}
// HRESULT StgCreateDocfile(name, mode, reserved, IStorage**): read-only here.
W32(ole32, StgCreateDocfile) {
    if (arg(c, 3)) wr(arg(c, 3), 0);
    ret(c, STG_E_ACCESSDENIED, 4);
}
// CoTaskMemAlloc / CoTaskMemFree: the guest heap (STATSTG names come from it).
W32(ole32, CoTaskMemAlloc) { ret(c, galloc(std::max<uint32_t>(arg(c, 0), 1)), 1); }
W32(ole32, CoTaskMemFree) {
    if (arg(c, 0)) gfree(arg(c, 0));
    ret(c, 0, 1);
}

}  // namespace scimitar::imports
