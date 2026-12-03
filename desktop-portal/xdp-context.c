/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "xdp-context.h"

#include "account.h"
#include "background.h"
#include "camera.h"
#include "clipboard.h"
#include "credential.h"
#include "dynamic-launcher.h"
#include "email.h"
#include "file-chooser.h"
#include "gamemode.h"
#include "glib.h"
#include "global-shortcuts.h"
#include "inhibit.h"
#include "input-capture.h"
#include "location.h"
#include "memory-monitor.h"
#include "model-session.h"
#include "network-monitor.h"
#include "notification.h"
#include "open-uri.h"
#include "power-profile-monitor.h"
#include "print.h"
#include "proxy-resolver.h"
#include "realtime.h"
#include "registry.h"
#include "remote-desktop.h"
#include "screen-cast.h"
#include "screenshot.h"
#include "secret.h"
#include "settings.h"
#include "spoken-language.h"
#include "trash.h"
#include "usb.h"
#include "wallpaper.h"
#include "xdp-app-info-registry.h"
#include "xdp-dbus.h"
#include "xdp-documents.h"
#include "xdp-entitlements.h"
#include "xdp-impl-dbus.h"
#include "xdp-method-info.h"
#include "xdp-permissions.h"
#include "xdp-portal-config.h"
#include "xdp-request.h"
#include "xdp-session-persistence.h"
#include "xdp-utils.h"

typedef struct _XdpEnvOverride
{
  char *name;
  char *override; /* NULL = unset */
  char *original;
  gboolean was_set;
} XdpEnvOverride;

enum
{
  PEER_DISCONNECT,
  N_SIGNALS,
};

static guint signals[N_SIGNALS] = { 0 };

struct _XdpContext
{
  GObject parent_instance;

  gboolean verbose;

  GArray *env_overrides; /* XdpEnvOverride */

  XdpPortalConfig *portal_config;
  GDBusConnection *connection;
  XdpDbusImplLockdown *lockdown_impl;
  XdpDbusImplAccess *access_impl;
  guint peer_disconnect_handle_id;
  XdpAppInfoRegistry *app_info_registry;
  GHashTable *exported_portals; /* iface name -> GDBusInterfaceSkeleton */
  GHashTable *registered_object_paths; /* char *object_path set */
  GMutex registered_object_paths_lock;

  GCancellable *cancellable;
  GPtrArray *pending_inits; /* DexFuture */
  GHashTable *experimental_portals; /* char *portal_name set */
  gboolean shutting_down;
};

G_DEFINE_FINAL_TYPE (XdpContext,
                     xdp_context,
                     G_TYPE_OBJECT);

static GQuark quark_skeleton_entitlement;

static void
xdp_env_override_clear (gpointer data)
{
  XdpEnvOverride *override = data;

  g_free (override->name);
  g_free (override->override);
  g_free (override->original);
}

GArray *
xdp_context_capture_env_overrides (const char *first_name, ...)
{
  g_autoptr(GArray) overrides = NULL;
  va_list args;
  const char *name;

  overrides = g_array_new (FALSE, TRUE, sizeof (XdpEnvOverride));
  g_array_set_clear_func (overrides, xdp_env_override_clear);

  va_start (args, first_name);

  for (name = first_name; name != NULL; name = va_arg (args, const char *))
    {
      const char *override = va_arg (args, const char *);
      const char *current = g_getenv (name);
      XdpEnvOverride entry;

      entry.name = g_strdup (name);
      entry.override = g_strdup (override);
      entry.original = g_strdup (current);
      entry.was_set = current != NULL;

      g_array_append_val (overrides, entry);

      if (override != NULL)
        g_setenv (name, override, TRUE);
      else
        g_unsetenv (name);
    }

  va_end (args);

  return g_steal_pointer (&overrides);
}

static void
drain_portal_shutdown (void)
{
  while (g_main_context_iteration (NULL, FALSE))
    ;
  model_session_drain_control_calls ();
}

static void
xdp_context_dispose (GObject *object)
{
  XdpContext *context = XDP_CONTEXT (object);

  context->shutting_down = TRUE;

  if (context->peer_disconnect_handle_id)
    {
      g_assert (context->connection);
      xdp_connection_untrack_peer_disconnect (context->connection,
                                              context->peer_disconnect_handle_id);
      context->peer_disconnect_handle_id = 0;
    }

  g_debug ("Shutting down portal context");

  /* Cancel in-flight fibers and unexport all portals, then drain the main
   * context so cancelled fibers can run their cleanup (e.g. unclaiming
   * object paths) before we free the remaining resources. */
  if (context->exported_portals)
    {
      GHashTableIter iter;
      GDBusInterfaceSkeleton *skeleton;

      g_hash_table_iter_init (&iter, context->exported_portals);
      while (g_hash_table_iter_next (&iter, NULL, (gpointer *) &skeleton))
        {
          if (DEX_IS_DBUS_INTERFACE_SKELETON (skeleton))
            dex_dbus_interface_skeleton_cancel (DEX_DBUS_INTERFACE_SKELETON (skeleton));
          g_dbus_interface_skeleton_unexport (skeleton);
        }

      g_clear_pointer (&context->exported_portals, g_hash_table_unref);
    }

  g_cancellable_cancel (context->cancellable);
  g_clear_object (&context->cancellable);

  drain_portal_shutdown ();

  if (context->connection != NULL)
    {
      static const DexAsyncPairInfo flush =
        DEX_ASYNC_PAIR_INFO_BOOLEAN (g_dbus_connection_flush, g_dbus_connection_flush_finish);
      g_autoptr(DexFuture) flushed = dex_future_first (
        dex_async_pair_new (context->connection, &flush), dex_timeout_new_seconds (1), NULL);
      while (dex_future_is_pending (flushed))
        g_main_context_iteration (NULL, TRUE);
    }

  g_clear_object (&context->portal_config);
  g_clear_object (&context->connection);
  g_clear_object (&context->lockdown_impl);
  g_clear_object (&context->access_impl);
  g_clear_object (&context->app_info_registry);

  if (context->registered_object_paths)
    {
      g_clear_pointer (&context->registered_object_paths, g_hash_table_unref);
      g_mutex_clear (&context->registered_object_paths_lock);
    }

  g_clear_pointer (&context->experimental_portals, g_hash_table_unref);
  g_clear_pointer (&context->env_overrides, g_array_unref);

  G_OBJECT_CLASS (xdp_context_parent_class)->dispose (object);
}

static void
xdp_context_class_init (XdpContextClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_context_dispose;

  signals[PEER_DISCONNECT] =
    g_signal_new ("peer-disconnect",
                  G_TYPE_FROM_CLASS (object_class),
                  G_SIGNAL_RUN_LAST,
                  0, NULL, NULL, NULL,
                  G_TYPE_NONE, 1,
                  G_TYPE_STRING);

  quark_skeleton_entitlement =
    g_quark_from_static_string ("-xdp-skeleton-entitlement");
}

static void
xdp_context_init (XdpContext *context)
{
}

void
xdp_context_restore_launch_environment (XdpContext        *context,
                                        GAppLaunchContext *launch_context)
{
  for (size_t i = 0; i < context->env_overrides->len; i++)
    {
      XdpEnvOverride *o = &g_array_index (context->env_overrides,
                                          XdpEnvOverride, i);

      if (o->was_set)
        g_app_launch_context_setenv (launch_context, o->name, o->original);
      else
        g_app_launch_context_unsetenv (launch_context, o->name);
    }
}

XdpContext *
xdp_context_new (gboolean  opt_verbose,
                 GArray   *env_overrides)
{
  XdpContext *context = g_object_new (XDP_TYPE_CONTEXT, NULL);

  context->verbose = opt_verbose;
  context->env_overrides = env_overrides;
  context->cancellable = g_cancellable_new ();
  context->portal_config = xdp_portal_config_new (context);
  context->app_info_registry = xdp_app_info_registry_new ();
  context->exported_portals = g_hash_table_new_full (g_str_hash, g_str_equal,
                                                     g_free,
                                                     g_object_unref);
  context->registered_object_paths =
    g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  g_mutex_init (&context->registered_object_paths_lock);

  context->experimental_portals = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);

  return context;
}

gboolean
xdp_context_is_verbose (XdpContext *context)
{
  return context->verbose;
}

gboolean
xdp_context_is_cancelled (XdpContext *context)
{
  return context->shutting_down ||
         g_cancellable_is_cancelled (context->cancellable);
}

XdpAppInfoRegistry *
xdp_context_get_app_info_registry (XdpContext *context)
{
  return context->app_info_registry;
}

GDBusConnection *
xdp_context_get_connection (XdpContext *context)
{
  return context->connection;
}

XdpPortalConfig *
xdp_context_get_config (XdpContext *context)
{
  return context->portal_config;
}

XdpDbusImplLockdown *
xdp_context_get_lockdown_impl (XdpContext *context)
{
  return context->lockdown_impl;
}

XdpDbusImplAccess *
xdp_context_get_access_impl (XdpContext *context)
{
  return context->access_impl;
}

static gboolean
method_needs_request (GDBusMethodInvocation *invocation)
{
  const char *interface;
  const char *method;
  const XdpMethodInfo *method_info;

  interface = g_dbus_method_invocation_get_interface_name (invocation);
  method = g_dbus_method_invocation_get_method_name (invocation);

  method_info = xdp_method_info_find (interface, method);

  if (!method_info)
    g_warning ("Support for %s::%s missing in %s",
               interface, method, G_STRLOC);

  return method_info ?  method_info->uses_request : TRUE;
}

static gboolean
check_entitlement (GDBusInterfaceSkeleton *interface,
                   GDBusMethodInvocation  *invocation,
                   XdpAppInfo             *app_info)
{
  XdpEntitlement entitlement;
  XdpEntitlements *entitlements;
  g_autoptr(GError) error = NULL;

  entitlement = GPOINTER_TO_UINT (g_object_get_qdata (G_OBJECT (interface),
                                                      quark_skeleton_entitlement));
  if (entitlement == XDP_ENTITLEMENT_NONE)
    return TRUE;

  entitlements = xdp_app_info_get_entitlements (app_info);

  if (!xdp_entitlements_check (entitlements, &error, entitlement, 0))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return FALSE;
    }

  return TRUE;
}

static gboolean
authorize_callback_fiber (GDBusInterfaceSkeleton *interface,
                          GDBusMethodInvocation  *invocation,
                          gpointer                user_data)
{
  XdpContext *context = XDP_CONTEXT (user_data);
  g_autoptr(XdpAppInfo) app_info = NULL;
  g_autoptr(GError) error = NULL;

  app_info = dex_await_object (xdp_app_info_registry_ensure_future (
      context->app_info_registry,
      invocation),
    &error);

  if (app_info == NULL)
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_ACCESS_DENIED,
                                             "Portal operation not allowed: %s", error->message);
      return FALSE;
    }

  if (!check_entitlement (interface, invocation, app_info))
    return FALSE;

  g_object_set_data_full (G_OBJECT (invocation), "xdp-app-info",
                          g_steal_pointer (&app_info), g_object_unref);

  return TRUE;
}

static gboolean
authorize_callback (GDBusInterfaceSkeleton *interface,
                    GDBusMethodInvocation  *invocation,
                    gpointer                user_data)
{
  XdpContext *context = XDP_CONTEXT (user_data);
  g_autoptr(DexFuture) future = NULL;
  g_autoptr(XdpAppInfo) app_info = NULL;
  g_autoptr(GError) error = NULL;

  future = xdp_app_info_registry_ensure_future (context->app_info_registry,
                                                invocation);
  dex_thread_wait_for (dex_ref (future), NULL);

  app_info = dex_await_object (g_steal_pointer (&future), &error);
  if (app_info == NULL)
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_ACCESS_DENIED,
                                             "Portal operation not allowed: %s", error->message);
      return FALSE;
    }

  g_object_set_data_full (G_OBJECT (invocation), "xdp-app-info",
                          g_object_ref (app_info), g_object_unref);

  if (!check_entitlement (interface, invocation, app_info))
    return FALSE;

  if (method_needs_request (invocation))
    {
      if (!xdp_request_init_invocation (invocation, context, app_info, &error))
        {
          g_dbus_method_invocation_return_gerror (invocation, error);
          return FALSE;
        }
    }

  return TRUE;
}

void
xdp_context_take_and_export_portal (XdpContext             *context,
                                    GDBusInterfaceSkeleton *skeleton_,
                                    XdpEntitlement          entitlement,
                                    XdpContextExportFlags   flags)
{
  g_autoptr(GDBusInterfaceSkeleton) skeleton = skeleton_;
  g_autoptr(GError) error = NULL;
  const char *name;

  g_return_if_fail (XDP_IS_CONTEXT (context));
  g_return_if_fail (G_IS_DBUS_INTERFACE_SKELETON (skeleton));

  g_object_set_qdata (G_OBJECT (skeleton), quark_skeleton_entitlement,
                      GUINT_TO_POINTER (entitlement));

  name = g_dbus_interface_skeleton_get_info (skeleton)->name;

  if (flags & XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_THREAD)
    {
      g_dbus_interface_skeleton_set_flags (
        skeleton,
        G_DBUS_INTERFACE_SKELETON_FLAGS_HANDLE_METHOD_INVOCATIONS_IN_THREAD);
    }

  if (flags & XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER)
    {
      dex_dbus_interface_skeleton_set_flags (
        DEX_DBUS_INTERFACE_SKELETON (skeleton),
        DEX_DBUS_INTERFACE_SKELETON_FLAGS_HANDLE_METHOD_INVOCATIONS_IN_FIBER);
    }

  if (!(flags & XDP_CONTEXT_EXPORT_FLAGS_SKIP_AUTH))
    {
      if (flags & XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER)
        {
          g_signal_connect_object (skeleton, "g-authorize-method",
                                   G_CALLBACK (authorize_callback_fiber),
                                   context,
                                   G_CONNECT_DEFAULT);
        }
      else
        {
          g_signal_connect_object (skeleton, "g-authorize-method",
                                   G_CALLBACK (authorize_callback),
                                   context,
                                   G_CONNECT_DEFAULT);
        }
    }

  if (g_dbus_interface_skeleton_export (skeleton,
                                        context->connection,
                                        DESKTOP_DBUS_PATH,
                                        &error))
    g_debug ("Providing portal %s", name);
  else
    g_warning ("Exporting portal failed: %s", error->message);

  g_hash_table_insert (context->exported_portals,
                       g_strdup (name),
                       g_steal_pointer (&skeleton));
}

GDBusInterfaceSkeleton *
xdp_context_get_portal (XdpContext *context,
                        const char *interface)
{
  return g_hash_table_lookup (context->exported_portals, interface);
}

gboolean
xdp_context_is_experimental_portal_enabled (XdpContext *context,
                                            const char *portal_name)
{
  return g_hash_table_contains (context->experimental_portals, portal_name);
}

static void
on_peer_disconnect (const char *name,
                    gpointer    user_data)
{
  XdpContext *context = XDP_CONTEXT (user_data);

  g_signal_emit (context, signals[PEER_DISCONNECT], 0, name);

  dex_future_disown (xdp_app_info_registry_delete_future (context->app_info_registry,
                                                          name));
}

static void
init_portal_in_fiber (XdpContext   *context,
                      DexFiberFunc  portal_init_func)
{
  g_autoptr(DexFuture) f = NULL;
  GCancellable *cancellable = context->cancellable;

  f = dex_future_first (dex_scheduler_spawn (NULL, 0,
                                             portal_init_func,
                                             context, NULL),
                        dex_cancellable_new_from_cancellable (cancellable),
                        NULL);

  if (context->pending_inits == NULL)
    context->pending_inits = g_ptr_array_new_with_free_func (dex_unref);

  g_ptr_array_add (context->pending_inits, g_steal_pointer (&f));
}

static void
await_pending_inits (XdpContext *context)
{
  g_autoptr(GPtrArray) pending_inits = g_steal_pointer (&context->pending_inits);
  g_autoptr(DexFuture) all = NULL;

  if (pending_inits == NULL)
    return;

  all = dex_future_allv ((DexFuture *const *) pending_inits->pdata,
                         pending_inits->len);

  while (dex_future_is_pending (all))
    g_main_context_iteration (g_main_context_get_thread_default (), TRUE);
}

gboolean
xdp_context_register (XdpContext       *context,
                      GDBusConnection  *connection,
                      GError          **error)
{
  XdpPortalConfig *portal_config = context->portal_config;
  XdpImplConfig *lockdown_impl_config;
  XdpImplConfig *access_impl_config;
  GQuark portal_errors G_GNUC_UNUSED;

  /* Read experimental portals */
  {
    const char *experimental_portal_env = g_getenv ("XDG_DESKTOP_PORTAL_ENABLE_EXPERIMENTAL");
    if (experimental_portal_env != NULL)
      {
        g_auto (GStrv) portals = g_strsplit (experimental_portal_env, ",", 0);
        for (size_t i = 0; portals[i] != NULL; i++)
            g_hash_table_add (context->experimental_portals, g_strdup (portals[i]));
      }
  }

  /* make sure errors are registered */
  portal_errors = XDG_DESKTOP_PORTAL_ERROR;

  g_set_object (&context->connection, connection);

  context->peer_disconnect_handle_id =
    xdp_connection_track_peer_disconnect (connection,
                                          on_peer_disconnect,
                                          context);

  if (!xdp_init_permission_store (connection, error))
    {
      g_prefix_error_literal (error, "No permission store: ");
      return FALSE;
    }

  if (!xdp_init_document_proxy (connection, error))
    {
      g_prefix_error_literal (error, "No document portal: ");
      return FALSE;
    }

  lockdown_impl_config = xdp_portal_config_find (portal_config, LOCKDOWN_DBUS_IMPL_IFACE);
  if (lockdown_impl_config != NULL)
    {
      context->lockdown_impl =
        xdp_dbus_impl_lockdown_proxy_new_sync (connection,
                                               G_DBUS_PROXY_FLAGS_NONE,
                                               lockdown_impl_config->dbus_name,
                                               DESKTOP_DBUS_PATH,
                                               NULL, NULL);
    }

  if (context->lockdown_impl == NULL)
    context->lockdown_impl = xdp_dbus_impl_lockdown_skeleton_new ();

  access_impl_config = xdp_portal_config_find (portal_config, ACCESS_DBUS_IMPL_IFACE);
  if (access_impl_config != NULL)
    {
      context->access_impl =
        xdp_dbus_impl_access_proxy_new_sync (connection,
                                             G_DBUS_PROXY_FLAGS_NONE,
                                             access_impl_config->dbus_name,
                                             DESKTOP_DBUS_PATH,
                                             NULL, NULL);
    }

  if (context->access_impl)
    {
        g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (context->access_impl),
                                          G_MAXINT);
    }

  init_portal_in_fiber (context, init_secret);
  init_memory_monitor (context);
  init_power_profile_monitor (context);
  init_network_monitor (context);
  init_proxy_resolver (context);
  init_trash (context);
  init_game_mode (context);
  init_realtime (context);
  init_portal_in_fiber (context, init_settings);
  init_file_chooser (context);
  init_open_uri (context);
  init_print (context);
  init_notification (context);
  init_inhibit (context);
#if HAVE_GEOCLUE
  init_location (context);
#endif
  init_camera (context);
  init_portal_in_fiber (context, init_screenshot);
  init_background (context);
  init_wallpaper (context);
  init_portal_in_fiber (context, init_account);
  init_email (context);
  init_spoken_language (context);
  init_portal_in_fiber (context, init_global_shortcuts);
  init_dynamic_launcher (context);
  init_screen_cast (context);
  init_remote_desktop (context);
  init_clipboard (context);
  init_input_capture (context);
  init_portal_in_fiber (context, init_credential);
#if HAVE_GUDEV
  init_usb (context);
#endif
  init_registry (context);

  await_pending_inits (context);

  return TRUE;
}

struct _XdpObjectPathClaim
{
  gatomicrefcount ref_count;
  XdpContext *context; /* (unowned) */
  char *object_path; /* (owned) */
};

XdpObjectPathClaim *
xdp_context_claim_object_path (XdpContext *context,
                               const char *object_path)
{
  XdpObjectPathClaim *claim;

  G_MUTEX_AUTO_LOCK (&context->registered_object_paths_lock, locker);

  if (g_hash_table_contains (context->registered_object_paths, object_path))
    return NULL;

  g_hash_table_add (context->registered_object_paths,
                    g_strdup (object_path));

  claim = g_new0 (XdpObjectPathClaim, 1);
  claim->context = context;
  claim->object_path = g_strdup (object_path);
  g_atomic_ref_count_init (&claim->ref_count);

  return claim;
}

const char *
xdp_object_path_claim_get_path (XdpObjectPathClaim *claim)
{
  return claim->object_path;
}

XdpObjectPathClaim *
xdp_object_path_claim_ref (XdpObjectPathClaim *claim)
{
  g_atomic_ref_count_inc (&claim->ref_count);
  return claim;
}

void
xdp_object_path_claim_unref (XdpObjectPathClaim *claim)
{
  if (!claim)
    return;

  if (!g_atomic_ref_count_dec (&claim->ref_count))
    return;

  G_MUTEX_AUTO_LOCK (&claim->context->registered_object_paths_lock, locker);
  g_hash_table_remove (claim->context->registered_object_paths,
                       claim->object_path);

  g_free (claim->object_path);
  g_free (claim);
}
