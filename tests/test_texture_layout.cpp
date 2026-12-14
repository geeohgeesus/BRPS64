#include "sar_texture_layout.h"
#include <cstdint>
#include <cstdio>

int main() {
    sar::TextureLayout array{1024,1024,64,4,6,1,16,4,0,false,true,0};
    // The six BC7 mips occupy 1,397,760 bytes before layer alignment.
    if (sar::texture_storage(array) != 89653248) return 1;
    sar::TextureLayout linear{4096,11264,1,1,1,1,1,1,4096,false,true,0};
    if (sar::texture_storage(linear) != 46137344) return 2;
    sar::TextureLayout rgb{1920,1080,1,1,1,0,4,1,7680,false,true,0};
    if (sar::texture_storage(rgb) != 8323072) return 3;
    sar::TextureLayout cube{128,128,1,8,1,1,4,1,0,false,true,0};
    if (sar::texture_storage(cube) != 393216) return 4;
    sar::TextureLayout tiny{5,5,1,1,1,1,8,4,0,true,true,4};
    if (sar::texture_storage(tiny) != 65536) return 5;
    sar::TextureLayout unknown{1024,1024,1,1,1,1,16,1,0,false,false,0};
    if (sar::texture_storage(unknown) != 16777216) return 6;
    sar::TextureLayout huge{INT32_MAX,INT32_MAX,INT32_MAX,2,16,16,16,1,0,false,true,0};
    if (sar::texture_storage(huge) != 0) return 7;
    const auto bc7 = sar::material_mip_tail(2048, 2048, 12, 16, 4);
    if (bc7.first != 3 || bc7.offset != 5505024 || bc7.width != 256 ||
        bc7.height != 256 || bc7.levels != 9) return 8;
    const auto bc1 = sar::material_mip_tail(2048, 2048, 8, 8, 4);
    if (bc1.offset != 2752512 || bc1.levels != 5) return 9;
    const auto narrow = sar::material_mip_tail(1025, 17, 2, 8, 4);
    if (narrow.offset != 16896 || narrow.width != 512 || narrow.height != 8 ||
        narrow.first != 1 || narrow.levels != 1) return 10;
    const auto single = sar::material_mip_tail(2048, 2048, 1, 16, 0);
    if (single.first || single.offset) return 11;
    std::puts("Verified compressed arrays, pitched images, cube faces, mip alignment and size limits");
    return 0;
}
