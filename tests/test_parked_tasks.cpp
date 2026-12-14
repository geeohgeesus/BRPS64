#include "../runtime/graphics/sar_parked_tasks.h"
#include <cassert>

int main() {
    using sar_tasks::Match;
    uint64_t slot = 0xdeadbeef;
    assert(sar_tasks::publish_stack(&slot, &slot, 0x8000) == 0x8000);

    sar_tasks::Parked<int> tasks;
    int a = 1, b = 2;
    sar_tasks::Frame first{}, second{};
    first[1] = second[1] = 0x710f85bfd8;
    first[18] = 0x200;
    second[18] = 0x300;

    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x300, 0x8000, second, &b);
    assert(tasks.take(0x200, 0x8000, first).task == &a);
    assert(tasks.take(0x400, 0xa000, second).task == &b);
    assert(tasks.take(0x300, 0x8000, second).match == Match::missing);

    // Two identical frames at different stacks cannot identify a relocated copy.
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x300, 0x9000, first, &b);
    assert(tasks.take(0x400, 0xb000, first).match == Match::ambiguous);
    assert(tasks.size() == 2);
    assert(tasks.take(0x400, 0x8000, first).task == &a);
    assert(tasks.take(0x300, 0x9000, first).task == &b);

    // The game can copy a stack reference, then reuse its publication slot.
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x200, 0x9000, second, &b);
    auto recovered = tasks.take(0x400, 0x8000, first);
    assert(recovered.task == &a && recovered.match == Match::recovered);
    assert(tasks.take(0x200, 0x9000, second).task == &b);

    // The return PC and SP alone do not identify the owner of a copied frame.
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x300, 0x8000, second, &b);
    recovered = tasks.take(0x200, 0x8000, second);
    assert(recovered.task == &b && recovered.match == Match::recovered);
    assert(tasks.take(0x200, 0x8000, first).task == &a);

    // A guest may edit a saved register. Keep both tasks if the edit is ambiguous.
    auto edited = first;
    edited[7] = 42;
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x200, 0x8000, second, &b);
    assert(tasks.take(0x200, 0x8000, edited).match == Match::ambiguous);
    assert(tasks.take(0x200, 0x8000, first).task == &a);
    assert(tasks.take(0x200, 0x8000, second).task == &b);
    tasks.save(0x200, 0x8000, first, &a);
    assert(tasks.take(0x200, 0x8000, edited).task == &a);

    // Identical publications to the same slot leave the newest writer there.
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x200, 0x8000, first, &b);
    assert(tasks.take(0x200, 0x8000, first).task == &b);
    assert(tasks.take(0x400, 0x8000, first).task == &a);

    // Republishing the same host continuation invalidates its old copy.
    tasks.save(0x200, 0x8000, first, &a);
    tasks.save(0x300, 0x9000, second, &a);
    assert(tasks.take(0x200, 0x8000, first).match == Match::missing);
    assert(tasks.take(0x300, 0x9000, second).task == &a);
    assert(tasks.size() == 0);
}
