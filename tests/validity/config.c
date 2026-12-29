// SPDX-License-Identifier: MIT
#include "validity-config.h"
#include <sys/stat.h>
#include <unistd.h>

#ifndef RK_VALIDITY_PARENT
#error "Define RK_VALIDITY_PARENT to a private test directory"
#endif

int main (void)
{
  struct stat st;
  const char *dir = RK_VALIDITY_PARENT "/validity";
  const char *serial = RK_VALIDITY_PARENT "/validity/product_serial";
  g_autofree char *saved = NULL;
  g_autofree char *limit = g_strnfill (255, 'a');
  g_autofree char *too_long = g_strnfill (256, 'a');
  g_assert_true (validity_field_valid (limit));
  g_assert_false (validity_field_valid (too_long));
  g_assert_false (validity_field_valid ("\xff"));
  g_assert_false (validity_field_valid (""));
  g_assert_false (validity_field_valid ("x\ny"));
  g_assert_false (validity_field_valid (NULL));
  g_assert_true (validity_field_valid ("HP sample model"));
  g_assert_cmpstr (validity_config_state (), ==, "missing");
  g_assert_false (validity_config_save ("", "abc", NULL));
  g_assert_cmpstr (validity_config_state (), ==, "missing");
  g_assert_true (validity_config_save ("sample", "abc", NULL));
  g_assert_cmpstr (validity_config_state (), ==, "configured");
  g_assert_cmpint (stat (dir, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0700);
  g_assert_cmpint (stat (serial, &st), ==, 0);
  g_assert_cmpint (st.st_mode & 0777, ==, 0600);
  g_assert_false (validity_config_save ("other", "xyz", NULL));
  g_assert_true (g_file_get_contents (serial, &saved, NULL, NULL));
  g_assert_cmpstr (saved, ==, "abc");
  g_assert_cmpint (chmod (serial, 0644), ==, 0);
  g_assert_cmpstr (validity_config_state (), ==, "incomplete");
  g_assert_false (validity_config_save ("other", "xyz", NULL));
  g_assert_cmpint (unlink (serial), ==, 0);
  g_assert_cmpstr (validity_config_state (), ==, "incomplete");
  g_assert_false (validity_config_save ("other", "xyz", NULL));
  return 0;
}
