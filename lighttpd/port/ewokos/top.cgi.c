/*
 * top.cgi -- serve the top process listing as a web page.
 * Same pattern as sysinfo.cgi: fork/exec the CLI tool with stdout
 * inherited (the CGI stdout pipe to lighttpd), wrapping the listing
 * in <pre>.  Unlike the interactive terminal top, `top -l` is one-shot
 * and lists EVERY process (no screen-height paging, no ANSI escapes);
 * the page auto-refreshes instead.
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/wait.h>
#include "cgi_page.h"

int main(void) {
    cgi_head("Processes — top", "Processes", "/bin/top -l");
    fflush(stdout); /* drain before fork so the child never re-emits it */

    int pid = fork();
    if(pid == 0) {
        char* argv[] = { "top", "-l", NULL };
        execv("/bin/top", argv);
        printf("execv /bin/top failed\n");
        _exit(1);
    }
    if(pid > 0) {
        int status;
        waitpid(pid, &status, 0);
    }
    else {
        printf("fork failed\n");
    }

    cgi_tail("/bin/top -l");
    fflush(stdout);
    return 0;
}