/*
 * svcinfo.cgi -- serve the kernel syscall counters as a web page.
 * Same pattern as sysinfo.cgi: fork/exec the CLI tool with stdout
 * inherited (the CGI stdout pipe to lighttpd), wrapping the listing
 * in <pre>.  `svcinfo -2` keeps the curses view's two column-major
 * columns but prints ALL services on one page (no pagination); the
 * page auto-refreshes instead of the terminal's 1s redraw loop.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include "cgi_page.h"

int main(void) {
    cgi_head("Syscall Counters — svcinfo", "Syscall Counters", "/bin/svcinfo -2");
    fflush(stdout); /* drain before fork so the child never re-emits it */

    int pid = fork();
    if(pid == 0) {
        char* argv[] = { "svcinfo", "-2", NULL };
        execv("/bin/svcinfo", argv);
        printf("execv /bin/svcinfo failed\n");
        _exit(1);
    }
    if(pid > 0) {
        int status;
        waitpid(pid, &status, 0);
    }
    else {
        printf("fork failed\n");
    }

    cgi_tail("/bin/svcinfo -2");
    fflush(stdout);
    return 0;
}