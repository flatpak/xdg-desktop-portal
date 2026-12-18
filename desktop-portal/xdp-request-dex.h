/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#pragma once

#include "xdp-dbus.h"
#include "xdp-types.h"

#define XDP_TYPE_REQUEST_DEX (xdp_request_dex_get_type ())
G_DECLARE_FINAL_TYPE (XdpRequestDex,
                      xdp_request_dex,
                      XDP, REQUEST_DEX,
                      XdpDbusRequestSkeleton)

DexFuture * xdp_request_dex_new (XdpContext             *context,
                                 XdpAppInfo             *app_info,
                                 GDBusInterfaceSkeleton *skeleton,
                                 GDBusProxy             *proxy_impl,
                                 GVariant               *arg_options);

gboolean xdp_request_dex_export (XdpRequestDex  *request,
                                GError        **error);

void xdp_request_dex_close (XdpRequestDex *request);

gboolean xdp_request_dex_is_closed (XdpRequestDex *request);

void xdp_request_dex_emit_response (XdpRequestDex                *request,
                                    XdgDesktopPortalResponseEnum  response,
                                    GVariant                     *results);

const char * xdp_request_dex_get_object_path (XdpRequestDex *request);

XdpAppInfo * xdp_request_dex_get_app_info (XdpRequestDex *request);