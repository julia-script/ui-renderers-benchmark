// pidmem <pid>...: prints {"<pid>": [phys_footprint, lifetime_max_phys_footprint], ...} in bytes,
// for processes this tool cannot load libxbmem into (Chromium's browser, renderer and GPU process).
#include <libproc.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>

int main(int argc, char **argv) {
    printf("{");
    int first = 1;
    for (int i = 1; i < argc; i++) {
        int pid = atoi(argv[i]);
        struct rusage_info_v4 ri;
        if (proc_pid_rusage(pid, RUSAGE_INFO_V4, (rusage_info_t *)&ri) != 0) continue;
        printf("%s\"%d\": [%llu, %llu]", first ? "" : ", ", pid, ri.ri_phys_footprint, ri.ri_lifetime_max_phys_footprint);
        first = 0;
    }
    printf("}\n");
    return 0;
}
