/* MSG_PEEK emulation for EwokOS.
 *
 * libsocket/netd do not implement MSG_PEEK: recv() drops the flags and
 * every receive consumes the stream.  wget's fd_read_hunk() peeks
 * (repeatedly, with a growing buffer) before draining exactly one line,
 * so a consuming peek would swallow the HTTP status line and desync the
 * response parser.
 *
 * Linked with --wrap=recv --wrap=read --wrap=close: MSG_PEEK receives
 * are parked in a per-fd pushback buffer; subsequent read()/recv()
 * drain that buffer before touching the socket, and close() drops it.
 * Non-socket fds never get a slot, so plain file I/O passes through. */

#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>

int __real_recv (int fd, void *buf, unsigned int n, int flags);
ssize_t __real_read (int fd, void *buf, size_t n);
int __real_close (int fd);

struct peek_buf
{
  int fd;
  char *data;
  int len;
  int cap;
};

#define PEEK_SLOTS 16
static struct peek_buf peeks[PEEK_SLOTS];

static struct peek_buf *
peek_slot (int fd, int create)
{
  int i;
  struct peek_buf *free_slot = NULL;
  for (i = 0; i < PEEK_SLOTS; i++)
    {
      if (peeks[i].fd == fd && peeks[i].data != NULL)
        return &peeks[i];
      if (free_slot == NULL && peeks[i].data == NULL)
        free_slot = &peeks[i];
    }
  if (create && free_slot != NULL)
    {
      free_slot->fd = fd;
      free_slot->len = 0;
      return free_slot;
    }
  return NULL;
}

static void
peek_drop (int fd)
{
  struct peek_buf *p = peek_slot (fd, 0);
  if (p != NULL)
    {
      free (p->data);
      p->data = NULL;
      p->len = p->cap = 0;
    }
}

/* Copy out up to n bytes, consuming them. */
static int
peek_drain (struct peek_buf *p, void *buf, int n)
{
  int k = p->len < n ? p->len : n;
  memcpy (buf, p->data, k);
  p->len -= k;
  if (p->len > 0)
    memmove (p->data, p->data + k, p->len);
  return k;
}

int
__wrap_recv (int fd, void *buf, unsigned int n, int flags)
{
  struct peek_buf *p = peek_slot (fd, 0);

  if (!(flags & MSG_PEEK))
    {
      if (p != NULL && p->len > 0)
        return peek_drain (p, buf, (int) n);
      return __real_recv (fd, buf, n, flags);
    }

  /* MSG_PEEK: top the pushback buffer up to n bytes, then copy without
     consuming.  fd_read_hunk re-peeks with a growing buffer until it
     sees the line terminator, so returning only what was cached on the
     first peek would stall it. */
  p = peek_slot (fd, 1);
  if (p == NULL)
    return __real_recv (fd, buf, n, 0); /* no slot: degrade to consume */

  if (p->len < (int) n)
    {
      if (p->cap < (int) n)
        {
          char *grown = realloc (p->data, n);
          if (grown == NULL)
            return p->len > 0 ? p->len : -1;
          p->data = grown;
          p->cap = (int) n;
        }
      int r = __real_recv (fd, p->data + p->len, n - p->len, 0);
      if (r > 0)
        p->len += r;
      else if (r < 0 && p->len == 0)
        return r;
    }

  int k = p->len < (int) n ? p->len : (int) n;
  memcpy (buf, p->data, k);
  return k;
}

ssize_t
__wrap_read (int fd, void *buf, size_t n)
{
  struct peek_buf *p = peek_slot (fd, 0);
  if (p != NULL && p->len > 0)
    return peek_drain (p, buf, (int) n);
  return __real_read (fd, buf, n);
}

int
__wrap_close (int fd)
{
  peek_drop (fd);
  return __real_close (fd);
}