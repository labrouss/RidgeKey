/* SPDX-License-Identifier: MIT */
#pragma once
#include <glib.h>

const char *validity_config_state (void);
gboolean validity_config_save (const char *product, const char *serial, GError **error);
gboolean validity_field_valid (const char *value);
