/* wolfssl-file.c -- file-loading glue for wget's OpenSSL backend on the
   EwokOS SDK wolfSSL (NO_FILESYSTEM build).

   SSL_CTX_load_verify_locations / SSL_CTX_use_certificate_file /
   SSL_CTX_use_PrivateKey_file are not compiled into the SDK wolfSSL, so
   implement them here on top of the buffer APIs.  wolfSSL_X509_load_crl_file
   is declared by wolfssl/ssl.h (the X509_load_crl_file macro maps to it) but
   also absent from the library; --crl-file is unsupported on this port and
   the stub makes wget report the failure cleanly instead of failing to link. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>

#include <wolfssl/ssl.h>

#include "wolfssl-file.h"

/* Read a whole file into a malloc'd buffer.  Returns NULL on any failure. */
static unsigned char *
read_whole_file (const char *path, long *size_out)
{
  FILE *fp = fopen (path, "rb");
  long size;
  unsigned char *buf;

  if (fp == NULL)
    return NULL;
  if (fseek (fp, 0, SEEK_END) != 0 || (size = ftell (fp)) < 0
      || fseek (fp, 0, SEEK_SET) != 0)
    {
      fclose (fp);
      return NULL;
    }
  buf = malloc (size > 0 ? (size_t) size : 1);
  if (buf == NULL)
    {
      fclose (fp);
      return NULL;
    }
  if (size > 0 && fread (buf, 1, (size_t) size, fp) != (size_t) size)
    {
      free (buf);
      fclose (fp);
      return NULL;
    }
  fclose (fp);
  *size_out = size;
  return buf;
}

int
SSL_CTX_load_verify_locations (WOLFSSL_CTX *ctx, const char *file,
                               const char *dir)
{
  int loaded = 0;

  if (file != NULL)
    {
      long size;
      unsigned char *buf = read_whole_file (file, &size);
      if (buf != NULL)
        {
          if (wolfSSL_CTX_load_verify_buffer (ctx, buf, size,
                                              WOLFSSL_FILETYPE_PEM)
              == WOLFSSL_SUCCESS)
            loaded = 1;
          free (buf);
        }
    }

  if (dir != NULL)
    {
      DIR *d = opendir (dir);
      if (d != NULL)
        {
          struct dirent *ent;
          while ((ent = readdir (d)) != NULL)
            {
              char path[1024];
              struct stat st;
              long size;
              unsigned char *buf;

              if (ent->d_name[0] == '.')
                continue;
              snprintf (path, sizeof path, "%s/%s", dir, ent->d_name);
              if (stat (path, &st) != 0 || !S_ISREG (st.st_mode))
                continue;
              buf = read_whole_file (path, &size);
              if (buf == NULL)
                continue;
              if (wolfSSL_CTX_load_verify_buffer (ctx, buf, size,
                                                  WOLFSSL_FILETYPE_PEM)
                  == WOLFSSL_SUCCESS)
                loaded = 1;
              free (buf);
            }
          closedir (d);
        }
    }

  return loaded ? 1 : 0;
}

int
SSL_CTX_use_certificate_file (WOLFSSL_CTX *ctx, const char *file, int format)
{
  long size;
  unsigned char *buf = read_whole_file (file, &size);
  int ret;

  if (buf == NULL)
    return 0;
  ret = wolfSSL_CTX_use_certificate_buffer (ctx, buf, size, format);
  free (buf);
  return ret == WOLFSSL_SUCCESS ? 1 : 0;
}

int
SSL_CTX_use_PrivateKey_file (WOLFSSL_CTX *ctx, const char *file, int format)
{
  long size;
  unsigned char *buf = read_whole_file (file, &size);
  int ret;

  if (buf == NULL)
    return 0;
  ret = wolfSSL_CTX_use_PrivateKey_buffer (ctx, buf, size, format);
  free (buf);
  return ret == WOLFSSL_SUCCESS ? 1 : 0;
}

/* CRL file loading needs wolfSSL's filesystem CRL support, which the SDK
   build does not carry.  Fail cleanly; wget logs the error and exits. */
int
wolfSSL_X509_load_crl_file (WOLFSSL_X509_LOOKUP *lookup, const char *file,
                            int type)
{
  (void) lookup;
  (void) file;
  (void) type;
  return 0;
}