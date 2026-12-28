// Stands in for the program so the bundle can be checked before it exists. Reads state only.
#include "../../include/bloodvnc.h"
#include <stdio.h>
int main(void) {
    uint8_t b[1024];
    int32_t n = bv_shell_data_dir(b, sizeof b);
    printf("abi %d, codecs %d, start at login %d, login service %d, data folder %s\n", bv_abi_version(), bv_view_codecs(),
           bv_shell_autostart(0), bv_shell_service(0), n > 0 ? "ok" : "missing");
    return n > 0 ? 0 : 1;
}
