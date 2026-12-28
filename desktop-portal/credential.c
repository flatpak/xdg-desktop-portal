/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "credential.h"

#include <stdint.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-dbus-experimental.h"
#include "xdp-handler-dbus-experimental.h"
#include "xdp-portal-config.h"
#include "xdp-request-dex.h"
#include "xdp-utils.h"

static gboolean
handle_create_credential (XdpDbusCredential *object,
                          GDBusMethodInvocation         *invocation,
                          const char                    *arg_parent_window,
                          const char                    *arg_origin,
                          const char                    *arg_type,
                          GVariant                      *arg_options);

static gboolean
handle_get_credential (XdpDbusCredential *object,
                       GDBusMethodInvocation         *invocation,
                       const char                    *arg_parent_window,
                       const char                    *arg_origin,
                       GVariant                      *arg_options);

struct _XdpCredential
{
  XdpDbusCredentialSkeleton parent_instance;

  XdpContext *context;
  XdpDbusHandlerCredential *handler;
};

#define XDP_TYPE_CREDENTIAL (xdp_credential_get_type ())
G_DECLARE_FINAL_TYPE (XdpCredential,
                      xdp_credential,
                      XDP, CREDENTIAL,
                      XdpDbusCredentialSkeleton)

static void xdp_credential_iface_init (XdpDbusCredentialIface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (XdpCredential,
                               xdp_credential,
                               XDP_DBUS_TYPE_CREDENTIAL_SKELETON,
                               G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_CREDENTIAL,
                                                      xdp_credential_iface_init));

static void
xdp_credential_iface_init (XdpDbusCredentialIface *iface)
{
  iface->handle_create_credential = handle_create_credential;
  iface->handle_get_credential = handle_get_credential;
}

static void
xdp_credential_dispose (GObject *object)
{
  XdpCredential *credential = XDP_CREDENTIAL (object);

  g_clear_object (&credential->handler);

  G_OBJECT_CLASS (xdp_credential_parent_class)->dispose (object);
}

static void
xdp_credential_init (XdpCredential *credential)
{
}

static void
xdp_credential_class_init (XdpCredentialClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_credential_dispose;
}

static XdpCredential *
xdp_credential_new (XdpContext *context, XdpDbusHandlerCredential *handler)
{
  g_autoptr (XdpCredential) credential = NULL;

  credential = g_object_new (XDP_TYPE_CREDENTIAL, NULL);
  credential->context = context;
  credential->handler = g_object_ref (handler);

  g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (credential->handler), G_MAXINT);

  xdp_dbus_credential_set_conditional_create (XDP_DBUS_CREDENTIAL (credential), FALSE);
  xdp_dbus_credential_set_conditional_get (XDP_DBUS_CREDENTIAL (credential), FALSE);
  xdp_dbus_credential_set_hybrid_transport (XDP_DBUS_CREDENTIAL (credential), TRUE);
  xdp_dbus_credential_set_passkey_platform_authenticator (XDP_DBUS_CREDENTIAL (credential),
                                                                       TRUE);
  xdp_dbus_credential_set_user_verifying_platform_authenticator (
    XDP_DBUS_CREDENTIAL (credential), FALSE);
  xdp_dbus_credential_set_related_origins (XDP_DBUS_CREDENTIAL (credential), TRUE);
  xdp_dbus_credential_set_signal_all_accepted_credentials (XDP_DBUS_CREDENTIAL (credential),
                                                                        FALSE);
  xdp_dbus_credential_set_signal_current_user_details (XDP_DBUS_CREDENTIAL (credential),
                                                                    FALSE);
  xdp_dbus_credential_set_signal_unknown_credential (XDP_DBUS_CREDENTIAL (credential), FALSE);

  xdp_dbus_credential_set_version (XDP_DBUS_CREDENTIAL (credential), 1);

  return g_steal_pointer (&credential);
}

#define CREDENTIALSD_HANDLER_DBUS_NAME "xyz.iinuwa.credentialsd.Credentials"

static gboolean
validate_origin (const char  *origin,
                 GError     **error)
{
  if (origin[0] == '\0')
    {
      g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                   "origin must not be empty");
      return FALSE;
    }

  return TRUE;
}

static gboolean
validate_top_origin (const char  *key,
                     GVariant    *value,
                     GVariant    *options,
                     gpointer     user_data,
                     GError     **error)
{
  const char *top_origin = g_variant_get_string (value, NULL);

  if (top_origin[0] == '\0')
    {
      g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                   "'%s' must not be empty, omit it for a same-origin request", key);
      return FALSE;
    }

  return TRUE;
}

static GVariant *
add_request_handle (GVariant      *options,
                    XdpRequestDex *request)
{
  g_autoptr (GVariantDict) dict = g_variant_dict_new (options);

  g_variant_dict_insert (dict, "request_handle", "o",
                         xdp_request_dex_get_object_path (request));
  return g_variant_dict_end (dict);
}

static DexFuture *
close_handler_request (DexFuture *completed,
                       gpointer   user_data)
{
  return xdp_dbus_handler_request_call_close_future (XDP_DBUS_HANDLER_REQUEST (user_data));
}

/* The handler might not have exported its request yet. */
static DexFuture *
retry_close_handler_request (DexFuture *completed,
                             gpointer   user_data)
{
  return dex_future_catch (dex_timeout_new_msec (200),
                           close_handler_request,
                           g_object_ref (user_data), g_object_unref);
}

static DexFuture *
start_close_handler_request (DexFuture *completed,
                             gpointer   user_data)
{
  return dex_future_catch_loop (close_handler_request (NULL, user_data),
                                retry_close_handler_request,
                                g_object_ref (user_data), g_object_unref);
}

/* Closes the handler's request once the app closes its own request or
 * disconnects, until the returned future is released. */
static DexFuture *
forward_close (XdpCredential  *credential,
               XdpRequestDex  *request,
               GError        **error)
{
  XdpDbusHandlerRequest *handler_request;

  handler_request = dex_await_object (xdp_dbus_handler_request_proxy_new_future (
                                        g_dbus_proxy_get_connection (G_DBUS_PROXY (credential->handler)),
                                        G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
                                        CREDENTIALSD_HANDLER_DBUS_NAME,
                                        xdp_request_dex_get_object_path (request)),
                                      error);
  if (!handler_request)
    return NULL;

  return dex_future_then (xdp_request_dex_closed (request),
                          start_close_handler_request,
                          handler_request, g_object_unref);
}

static XdpOptionKey create_credential_options[] = {
  { "activation_token", G_VARIANT_TYPE_STRING, NULL },
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "top_origin", G_VARIANT_TYPE_STRING, validate_top_origin },
  { "public_key", G_VARIANT_TYPE_STRING, NULL },
};

static GVariant *
create_credential_validate_options (GVariant *arg_options, GError **error)
{
  g_auto (GVariantBuilder) options = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  gboolean validated;

  validated = xdp_filter_options (arg_options, &options, create_credential_options,
                                  G_N_ELEMENTS (create_credential_options), NULL, error);
  if (!validated)
    return NULL;

  return g_variant_ref_sink (g_variant_builder_end (&options));
}

static gboolean
handle_create_credential (XdpDbusCredential *object,
                          GDBusMethodInvocation         *invocation,
                          const char                    *arg_parent_window,
                          const char                    *arg_origin,
                          const char                    *arg_type,
                          GVariant                      *arg_options)
{
  XdpCredential *credential = XDP_CREDENTIAL (object);
  g_autoptr (XdpDbusHandlerCredentialCreateCredentialResult) result = NULL;
  g_autoptr (XdpRequestDex) request = NULL;
  g_autoptr (DexFuture) closer = NULL;
  g_autoptr (GVariant) options = NULL;
  g_autoptr (GError) error = NULL;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  const char *app_id = xdp_app_info_get_id (app_info);

  if (!validate_origin (arg_origin, &error))
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  options = create_credential_validate_options (arg_options, &error);
  if (!options)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = dex_await_object (xdp_request_dex_new (credential->context, app_info,
                                                   G_DBUS_INTERFACE_SKELETON (object),
                                                   NULL,
                                                   options),
                              &error);
  if (!request)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }
  if (!xdp_request_dex_export (request, &error))
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  closer = forward_close (credential, request, &error);
  if (!closer)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_credential_complete_create_credential (object, invocation,
                                                               xdp_request_dex_get_object_path (request));

  result = dex_await_boxed (xdp_dbus_handler_credential_call_create_credential_future (
                                credential->handler, arg_parent_window, arg_origin, arg_type,
                                add_request_handle (options, request), app_id),
                            &error);

  if (result)
    {
      xdp_request_dex_emit_response (request, result->response, result->results);
    }
  else
    {
      g_dbus_error_strip_remote_error (error);
      g_warning ("Handler call failed: %s (%d)", error->message, error->code);
      xdp_request_dex_emit_response (request, XDG_DESKTOP_PORTAL_RESPONSE_OTHER, NULL);
    }

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static XdpOptionKey get_credential_options[] = {
  { "activation_token", G_VARIANT_TYPE_STRING, NULL },
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "top_origin", G_VARIANT_TYPE_STRING, validate_top_origin },
  { "public_key", G_VARIANT_TYPE_STRING, NULL },
};

static GVariant *
get_credential_validate_options (GVariant *arg_options, GError **error)
{
  g_auto (GVariantBuilder) options = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  gboolean validated;

  validated = xdp_filter_options (arg_options, &options, get_credential_options,
                                  G_N_ELEMENTS (get_credential_options), NULL, error);
  if (!validated)
    return NULL;

  return g_variant_ref_sink (g_variant_builder_end (&options));
}

static gboolean
handle_get_credential (XdpDbusCredential *object,
                       GDBusMethodInvocation         *invocation,
                       const char                    *arg_parent_window,
                       const char                    *arg_origin,
                       GVariant                      *arg_options)
{
  XdpCredential *credential = XDP_CREDENTIAL (object);
  g_autoptr (XdpDbusHandlerCredentialGetCredentialResult) result = NULL;
  g_autoptr (XdpRequestDex) request = NULL;
  g_autoptr (DexFuture) closer = NULL;
  g_autoptr (GVariant) options = NULL;
  g_autoptr (GError) error = NULL;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  const char *app_id = xdp_app_info_get_id (app_info);

  if (!validate_origin (arg_origin, &error))
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  options = get_credential_validate_options (arg_options, &error);
  if (!options)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = dex_await_object (xdp_request_dex_new (credential->context, app_info,
                                                   G_DBUS_INTERFACE_SKELETON (object),
                                                   NULL,
                                                   options),
                              &error);
  if (!request)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }
  if (!xdp_request_dex_export (request, &error))
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  closer = forward_close (credential, request, &error);
  if (!closer)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation), error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_credential_complete_get_credential (object, invocation,
                                                            xdp_request_dex_get_object_path (request));

  result = dex_await_boxed (xdp_dbus_handler_credential_call_get_credential_future (
                                credential->handler, arg_parent_window, arg_origin,
                                add_request_handle (options, request), app_id),
                            &error);

  if (result)
    {
      xdp_request_dex_emit_response (request, result->response, result->results);
    }
  else
    {
      g_dbus_error_strip_remote_error (error);
      g_warning ("Handler call failed: %s (%d)", error->message, error->code);
      xdp_request_dex_emit_response (request, XDG_DESKTOP_PORTAL_RESPONSE_OTHER, NULL);
    }

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

DexFuture *
init_credential (gpointer user_data)
{
  XdpContext *context = XDP_CONTEXT (user_data);
  XdpPortalConfig *config = xdp_context_get_config (context);
  GDBusConnection *connection = xdp_context_get_connection (context);
  g_autoptr (XdpCredential) credential = NULL;
  g_autoptr (XdpDbusHandlerCredential) handler = NULL;
  g_autoptr (GError) error = NULL;
  XdpImplConfig *impl_config;
  g_autoptr (DexFuture) future = NULL;

  if (!xdp_context_is_experimental_portal_enabled (context, "Credential"))
    return dex_future_new_true ();

  g_info ("Enabling experimental Credential portal");

  impl_config = xdp_portal_config_find (config, CREDENTIAL_DBUS_IMPL_IFACE);
  if (impl_config == NULL)
    return dex_future_new_true ();

  future = xdp_dbus_handler_credential_proxy_new_future (
             connection, G_DBUS_PROXY_FLAGS_NONE,
             CREDENTIALSD_HANDLER_DBUS_NAME, DESKTOP_DBUS_PATH);
  handler = dex_await_object (g_steal_pointer (&future), &error);
  if (!handler)
    {
      g_warning ("Failed to create credential proxy: %s", error->message);
      return dex_future_new_false ();
    }

  credential = xdp_credential_new (context, handler);

  xdp_context_take_and_export_portal (context, G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&credential)),
                                      XDP_ENTITLEMENT_CREDENTIAL,
                                      XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER);

  return dex_future_new_true ();
}
