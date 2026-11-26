#include "muos.h"

int main(int argc, char** argv) {
    muos_puts("SDK-HELLO-OK\n");
    muos_puts("argc=");
    muos_putdec(argc);
    if (argc > 1) {
        muos_puts(" argv[1]=");
        muos_puts(argv[1]);
    }
    muos_puts("\n");
    return 0;
}
