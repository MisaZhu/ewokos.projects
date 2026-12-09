/*
 * sysinfo.cgi -- serve the sysinfo plain listing as a web page.
 * EwokOS execve() loads ELF only (no shebang scripts), so CGI programs
 * must be compiled binaries.  Rather than duplicate the accounting code,
 * this forks and execs `/bin/sysinfo -l` with stdout inherited (the CGI
 * stdout pipe to lighttpd), wrapping the listing in <pre>.  The page
 * auto-refreshes every 3 seconds like a small dashboard.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include "cgi_page.h"

int main(void) {
    cgi_head("System Info — sysinfo", "System Info", "/bin/sysinfo -l");
    fflush(stdout); /* drain before fork so the child never re-emits it */

    int pid = fork();
    if(pid == 0) {
        char* argv[] = { "sysinfo", "-l", NULL };
        execv("/bin/sysinfo", argv);
        printf("execv /bin/sysinfo failed\n");
        _exit(1);
    }
    if(pid > 0) {
        int status;
        waitpid(pid, &status, 0);
    }
    else {
        printf("fork failed\n");
    }

    cgi_tail("/bin/sysinfo -l");
    fflush(stdout);
    return 0;
}