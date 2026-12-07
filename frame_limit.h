#pragma once
#include <cstdint>
#include <cstring>

namespace frame_limit {
constexpr unsigned choices[]{60,90,120,144,0};
constexpr char tag[8]="R3CAP1";
struct Record {
    char signature[8];
    std::uint32_t fps, inverse;
};
static_assert(sizeof(Record)==16);
inline bool supported(unsigned fps) {
    for (unsigned choice:choices) if (fps==choice) return true;
    return false;
}
// The optional trailer follows the import and restoration data in .ra3fps.
// Legacy unlimited images have no trailer.
inline unsigned read(const void* section,size_t size) {
    if (size<sizeof(Record)) return 0;
    Record r;
    std::memcpy(&r,static_cast<const unsigned char*>(section)+size-sizeof(r),sizeof(r));
    return !std::memcmp(r.signature,tag,sizeof(tag)) && r.inverse==~r.fps &&
           supported(r.fps) ? r.fps : 0;
}
}
