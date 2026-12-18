/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */
#pragma once

#include <json-glib/json-glib.h>
#include <libdex.h>

typedef gboolean (*ModelReplyFunc) (JsonObject *parameters,
                                    gboolean    final,
                                    gpointer    data,
                                    GError    **error);

/* Called in a frontend fiber. Each call owns a separate connection. */
gboolean model_varlink_call (const char     *method,
                             JsonObject     *parameters,
                             gboolean        stream,
                             gboolean        retain_until_reply,
                             DexFuture      *cancelled,
                             ModelReplyFunc  reply,
                             gpointer        data,
                             GError        **error);

JsonObject *model_varlink_unary (const char *method,
                                 JsonObject *parameters,
                                 DexFuture  *cancelled,
                                 GError    **error);
