/* SPDX-License-Identifier: MIT */
#include "validity-config.h"
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <gio/gio.h>

#ifndef RK_VALIDITY_PARENT
#define RK_VALIDITY_PARENT "/Library/Application Support/RidgeKey"
#endif
#define DIRECTORY RK_VALIDITY_PARENT "/validity"

gboolean
validity_field_valid (const char *value)
{
  if (!value || !*value || strlen (value) > 255 || !g_utf8_validate (value, -1, NULL))
    return FALSE;
  for (const char *p = value; *p; p = g_utf8_next_char (p))
    if (g_unichar_iscntrl (g_utf8_get_char (p)))
      return FALSE;
  return TRUE;
}

static gboolean
private_file (const char *path)
{
  struct stat st;
  return lstat (path, &st) == 0 && S_ISREG (st.st_mode) && st.st_uid == geteuid () &&
         !(st.st_mode & 0077) && st.st_size > 0;
}

const char *
validity_config_state (void)
{
  struct stat st;
  if (lstat (RK_VALIDITY_PARENT, &st) || !S_ISDIR (st.st_mode) ||
      st.st_uid != geteuid () || (st.st_mode & 0022))
    return "incomplete";
  if (lstat (DIRECTORY, &st))
    return errno == ENOENT ? "missing" : "incomplete";
  if (!S_ISDIR (st.st_mode) || st.st_uid != geteuid () || (st.st_mode & 0077) ||
      !private_file (DIRECTORY "/product_name") || !private_file (DIRECTORY "/product_serial"))
    return "incomplete";
  return "configured";
}

/* Publish both verified files together, never replacing even an empty directory. */
gboolean
validity_config_save (const char *product, const char *serial, GError **error)
{
  char dir[] = RK_VALIDITY_PARENT "/.identity.XXXXXX";
  if (!validity_field_valid (product) || !validity_field_valid (serial) ||
      !g_str_equal (validity_config_state (), "missing") || !g_mkdtemp (dir))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Cannot create a new identity. Check the existing configuration.");
      return FALSE;
    }
  g_autofree char *name = g_build_filename (dir, "product_name", NULL);
  g_autofree char *number = g_build_filename (dir, "product_serial", NULL);
  if (g_file_set_contents_full (name, product, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error) &&
      g_file_set_contents_full (number, serial, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error))
    {
      if (renamex_np (dir, DIRECTORY, RENAME_EXCL) == 0)
        return TRUE;
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                           "Could not save the identity. Existing settings were preserved.");
    }
  unlink (name);
  unlink (number);
  rmdir (dir);
  return FALSE;
}
