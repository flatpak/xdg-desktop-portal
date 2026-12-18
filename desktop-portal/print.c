/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "print.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "xdp-context.h"
#include "xdp-dbus.h"
#include "xdp-impl-dbus.h"
#include "xdp-portal-config.h"
#include "xdp-request.h"
#include "xdp-utils.h"

typedef struct _Print Print;
typedef struct _PrintClass PrintClass;

struct _Print
{
  XdpDbusPrintSkeleton parent_instance;

  XdpDbusImplPrint *impl;
  XdpDbusImplLockdown *lockdown_impl;
};

struct _PrintClass
{
  XdpDbusPrintSkeletonClass parent_class;
};

GType print_get_type (void);
static void print_iface_init (XdpDbusPrintIface *iface);

G_DEFINE_TYPE_WITH_CODE (Print, print, XDP_DBUS_TYPE_PRINT_SKELETON,
                         G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_PRINT,
                                                print_iface_init));

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Print, g_object_unref)

static void
print_done (GObject *source,
            GAsyncResult *result,
            gpointer data)
{
  g_autoptr(XdpRequest) request = data;
  guint response = 2;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GError) error = NULL;

  REQUEST_AUTOLOCK (request);

  if (!xdp_dbus_impl_print_call_print_finish (XDP_DBUS_IMPL_PRINT (source),
                                              &response,
                                              &options,
                                              NULL,
                                              result,
                                              &error))
    {
      g_dbus_error_strip_remote_error (error);
      g_warning ("Backend call failed: %s", error->message);
    }

  if (request->exported)
    {
      g_auto(GVariantBuilder) opt_builder =
        G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

      xdp_dbus_request_emit_response (XDP_DBUS_REQUEST (request),
                                      response,
                                      g_variant_builder_end (&opt_builder));
      xdp_request_unexport (request);
    }
}

static gboolean
validate_supported_output_file_formats (const char  *key,
                                        GVariant    *value,
                                        GVariant    *options,
                                        gpointer     user_data,
                                        GError     **error)
{
  const char * const supported_output_file_formats[] = {
    "pdf",
    "ps",
    "svg",
    NULL,
  };
  g_auto(GStrv) strv = g_variant_dup_strv (value, NULL);

  if (g_strv_length (strv) == 0)
    {
      g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                   "Empty list of output file formats");
      return FALSE;
    }

  for (size_t i = 0; strv && strv[i]; i++)
    {
      if (!g_strv_contains (supported_output_file_formats, strv[i]))
        {
          g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                       "Output file format \"%s\" is not one of: pdf, ps, svg", strv[i]);
          return FALSE;
        }
    }

  return TRUE;
}

static XdpOptionKey print_options[] = {
  { "token", G_VARIANT_TYPE_UINT32, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "modal", G_VARIANT_TYPE_BOOLEAN, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "supported_output_file_formats", G_VARIANT_TYPE_STRING_ARRAY,
    validate_supported_output_file_formats, XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
};

static gboolean
handle_print (XdpDbusPrint *object,
              GDBusMethodInvocation *invocation,
              GUnixFDList *fd_list,
              const gchar *arg_parent_window,
              const gchar *arg_title,
              GVariant *arg_fd,
              GVariant *arg_options)
{
  Print *print = (Print *) object;
  XdpRequest *request = xdp_request_from_invocation (invocation);
  const char *app_id = xdp_app_info_get_id (request->app_info);
  g_autoptr(GError) error = NULL;
  g_autoptr(XdpDbusImplRequest) impl_request = NULL;
  g_auto(GVariantBuilder) opt_builder =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

  if (xdp_dbus_impl_lockdown_get_disable_printing (print->lockdown_impl))
    {
      g_debug ("Printing disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Printing disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }


  REQUEST_AUTOLOCK (request);

  if (!xdp_filter_options (arg_options, &opt_builder,
                           print_options, G_N_ELEMENTS (print_options),
                           NULL, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  impl_request = xdp_dbus_impl_request_proxy_new_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (print->impl)),
                                                       G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
                                                       g_dbus_proxy_get_name (G_DBUS_PROXY (print->impl)),
                                                       xdp_request_get_object_path (request),
                                                       NULL, &error);
  if (!impl_request)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_request_set_impl_request (request, impl_request);
  xdp_request_export (request, g_dbus_method_invocation_get_connection (invocation));

  xdp_dbus_impl_print_call_print(print->impl,
                                 xdp_request_get_object_path (request),
                                 app_id,
                                 arg_parent_window,
                                 arg_title,
                                 arg_fd,
                                 g_variant_builder_end (&opt_builder),
                                 fd_list,
                                 NULL,
                                 print_done,
                                 g_object_ref (request));

  xdp_dbus_print_complete_print (object, invocation, NULL, xdp_request_get_object_path (request));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static XdpOptionKey response_options[] = {
  { "settings", G_VARIANT_TYPE_VARDICT, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "page-setup", G_VARIANT_TYPE_VARDICT, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "token", G_VARIANT_TYPE_UINT32, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID }
};

static void
prepare_print_done (GObject *source,
                    GAsyncResult *result,
                    gpointer data)
{
  g_autoptr(XdpRequest) request = data;
  guint response = 2;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GError) error = NULL;

  REQUEST_AUTOLOCK (request);

  if (!xdp_dbus_impl_print_call_prepare_print_finish (XDP_DBUS_IMPL_PRINT (source),
                                                      &response,
                                                      &options,
                                                      result,
                                                      &error))
    {
      g_dbus_error_strip_remote_error (error);
      g_warning ("Backend call failed: %s", error->message);
    }

  if (request->exported)
    {
      g_auto(GVariantBuilder) opt_builder =
        G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

      if (response == 0)
        xdp_filter_options (options, &opt_builder,
                            response_options, G_N_ELEMENTS (response_options),
                            NULL, NULL);

      xdp_dbus_request_emit_response (XDP_DBUS_REQUEST (request),
                                      response,
                                      g_variant_builder_end (&opt_builder));

      xdp_request_unexport (request);
    }
}

static XdpOptionKey prepare_print_options[] = {
  { "modal", G_VARIANT_TYPE_BOOLEAN, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "accept_label", G_VARIANT_TYPE_STRING, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "supported_output_file_formats", G_VARIANT_TYPE_STRING_ARRAY,
    validate_supported_output_file_formats, XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "has_current_page", G_VARIANT_TYPE_BOOLEAN, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
  { "has_selected_pages", G_VARIANT_TYPE_BOOLEAN, NULL,
    XDP_OPTION_KEY_FLAGS_DROP_ON_INVALID },
};

static gboolean
handle_prepare_print (XdpDbusPrint *object,
                      GDBusMethodInvocation *invocation,
                      const gchar *arg_parent_window,
                      const gchar *arg_title,
                      GVariant *arg_settings,
                      GVariant *arg_page_setup,
                      GVariant *arg_options)
{
  Print *print = (Print *) object;
  XdpRequest *request = xdp_request_from_invocation (invocation);
  const char *app_id = xdp_app_info_get_id (request->app_info);
  g_autoptr(GError) error = NULL;
  g_autoptr(XdpDbusImplRequest) impl_request = NULL;
  g_auto(GVariantBuilder) opt_builder =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

  if (xdp_dbus_impl_lockdown_get_disable_printing (print->lockdown_impl))
    {
      g_debug ("Printing disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Printing disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  REQUEST_AUTOLOCK (request);

  if (!xdp_filter_options (arg_options, &opt_builder,
                           prepare_print_options, G_N_ELEMENTS (prepare_print_options),
                           NULL, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  impl_request = xdp_dbus_impl_request_proxy_new_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (print->impl)),
                                                       G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
                                                       g_dbus_proxy_get_name (G_DBUS_PROXY (print->impl)),
                                                       xdp_request_get_object_path (request),
                                                       NULL, &error);
  if (!impl_request)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_request_set_impl_request (request, impl_request);
  xdp_request_export (request, g_dbus_method_invocation_get_connection (invocation));

  xdp_dbus_impl_print_call_prepare_print (print->impl,
                                          xdp_request_get_object_path (request),
                                          app_id,
                                          arg_parent_window,
                                          arg_title,
                                          arg_settings,
                                          arg_page_setup,
                                          g_variant_builder_end (&opt_builder),
                                          NULL,
                                          prepare_print_done,
                                          g_object_ref (request));

  xdp_dbus_print_complete_prepare_print (object, invocation, xdp_request_get_object_path (request));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static void
print_iface_init (XdpDbusPrintIface *iface)
{
  iface->handle_print = handle_print;
  iface->handle_prepare_print = handle_prepare_print;
}

static void
print_dispose (GObject *object)
{
  Print *print = (Print *) object;

  g_clear_object (&print->impl);

  G_OBJECT_CLASS (print_parent_class)->dispose (object);
}

static void
print_init (Print *print)
{
}

static void
print_class_init (PrintClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = print_dispose;
}

static Print *
print_new (XdpDbusImplPrint    *impl,
           XdpDbusImplLockdown *lockdown_impl)
{
  Print *print;

  print = g_object_new (print_get_type (), NULL);
  print->impl = g_object_ref (impl);
  print->lockdown_impl = g_object_ref (lockdown_impl);

  xdp_dbus_print_set_version (XDP_DBUS_PRINT (print), 4);

  g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (print->impl), G_MAXINT);

  return print;
}

void
init_print (XdpContext *context)
{
  g_autoptr(Print) print = NULL;
  GDBusConnection *connection = xdp_context_get_connection (context);
  XdpPortalConfig *config = xdp_context_get_config (context);
  XdpImplConfig *impl_config;
  g_autoptr(XdpDbusImplPrint) impl = NULL;
  XdpDbusImplLockdown *lockdown_impl;
  g_autoptr(GError) error = NULL;

  impl_config = xdp_portal_config_find (config, PRINT_DBUS_IMPL_IFACE);
  if (impl_config == NULL)
    return;

  impl = xdp_dbus_impl_print_proxy_new_sync (connection,
                                             G_DBUS_PROXY_FLAGS_NONE,
                                             impl_config->dbus_name,
                                             DESKTOP_DBUS_PATH,
                                             NULL,
                                             &error);
  if (impl == NULL)
    {
      g_warning ("Failed to create print proxy: %s", error->message);
      return;
    }

  lockdown_impl = xdp_context_get_lockdown_impl (context);

  print = print_new (impl, lockdown_impl);

  xdp_context_take_and_export_portal (context,
                                      G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&print)),
                                      XDP_ENTITLEMENT_PRINT,
                                      XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_THREAD);
}
