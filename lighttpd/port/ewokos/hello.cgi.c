/*
 * hello.cgi -- minimal CGI demo for the EwokOS lighttpd port.
 * EwokOS execve() loads ELF only (no shebang scripts), so CGI programs
 * must be compiled binaries.
 */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    const char *qs = getenv("QUERY_STRING");
    const char *rm = getenv("REQUEST_METHOD");
    printf("Content-Type: text/plain\r\n\r\n");
    printf("Hello from lighttpd CGI on EwokOS!\n");
    printf("REQUEST_METHOD=%s\n", rm ? rm : "(null)");
    printf("QUERY_STRING=%s\n", qs ? qs : "");
    fflush(stdout);
    return 0;
}