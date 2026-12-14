#include "ps5host.h"

#include <signal.h>
#include <unistd.h>

int main(int argc, char **argv) {
    host_boot(argc, argv);
    for (;;) {
        pause();
    }
    return 0;
}
