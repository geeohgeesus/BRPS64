#include "../runtime/setup/language_menu.hpp"
#include <cassert>
#include <fstream>
#include <vector>
#include <string>


int main(int argc, char **argv) {
    using namespace sar_boot_ui;
    // A stalled display cannot stall the setup worker. Gameplay retains
    // its normal acquisition semantics and never polls the boot timeline.
    constexpr ProgressPresent setup(true,SAR_BOOT_SETUP), game(false,SAR_BOOT_SETUP);
    static_assert(setup.acquire_timeout()==0 && game.acquire_timeout()==UINT64_MAX);
    unsigned polls=0;
    auto busy=[&]{ ++polls; return 10u; };
    assert(game.ready(false,11,busy) && !polls);
    assert(setup.ready(false,0,busy) && !polls);
    assert(!setup.ready(true,0,busy));
    assert(!setup.ready(false,11,busy) && polls==1);
    assert(setup.ready(false,10,busy) && polls==2);
    assert(ProgressPresent(true,SAR_BOOT_ASSETS).acquire_timeout()==UINT64_MAX);
    assert(argc == 2);
    const char *root = argv[1];
    const auto file = std::string(root) + "/language.ini";
    static Canvas canvas;
    std::vector<Color> out(1920*1080);
    constexpr unsigned cross=0x4000, circle=0x2000, down=0x40, up=0x10, right=0x20;
    barrel_setup::LanguageMenu first;
    assert(first.needs_selection(root, 22));
    assert(!strcmp(br_game_language()->code,"fr-CA"));
    assert(!first.input(root, cross, cross));
    assert(!first.input(root, 0, 0));
    // Every option can be focused. The highlighted row stays inside the
    // visible page and the flight artwork to the right stays untouched.
    auto test_row = [&](int row) {
        const Color *frame = first.draw();
        assert(frame && frame == first.draw());
        for (int r=0; r<7; ++r)
            assert((frame[(260+90*r)*1920 + 472] == 0xffffcb84u) == (r == row));
    };
    const Color *frame = first.draw();
    const Color horizon = frame[650*1920+1580];
    copy_frame(out.data(),1920,1080,false,canvas,frame);
    assert(std::equal(frame,frame+out.size(),out.begin()));
    copy_frame(out.data(),1280,720,true,canvas,frame);
    assert(out[173*1280+315]==0xff84cbffu);
    for (int index = 0; index < BR_LANG_COUNT; ++index) {
        test_row(index < 3 ? index : index > 13 ? index - 10 : 3);
        assert(first.draw()[650*1920+1580] == horizon);
        assert(!first.input(root, down, down));
    }
    test_row(0);
    assert(!first.input(root, up, up));
    test_row(6);
    assert(!first.input(root, right, right));
    test_row(6);
    assert(!first.input(root, 0x80, 0x80));
    test_row(3);
    assert(!first.input(root, circle, circle));
    assert(!first.input(root, down, down));
    assert(first.input(root, cross, cross));
    assert(!strcmp(br_game_language()->code,"ja"));
    barrel_setup::LanguageMenu later;
    assert(!later.needs_selection(root, 4));
    assert(!strcmp(br_game_language()->code,"ja"));
    assert(!br_language_save_next(root, BR_LANG_COUNT));
    for (unsigned i=1; i<BR_LANG_COUNT; ++i) {
        assert(br_language_save_next(root, 0));
        assert(!later.needs_selection(root, br_languages[i].system_id));
        assert(br_game_language()==&br_languages[i]);
    }
    std::ofstream(file) << "language=bad";
    assert(later.needs_selection(root, -1));
    assert(!later.input("", down, down));
    assert(!later.input("", cross, cross)); // could not save
    const Color *error = later.draw();
    assert(error && error[350*1920 + 472] == 0xffffcb84u);
    assert(later.input("", circle, circle)); // session only
    assert(!strcmp(br_game_language()->code,"ja"));
    assert(first.needs_selection(root, -1));
}
