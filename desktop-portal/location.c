/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "location.h"

#include <geoclue.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib/gi18n.h>

#include "geoclue-dbus.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-dbus.h"
#include "xdp-impl-dbus.h"
#include "xdp-permissions.h"
#include "xdp-request-dex.h"
#include "xdp-session-dex.h"
#include "xdp-types.h"
#include "xdp-utils.h"

#define GEO_CLUE2_BUS_NAME "org.freedesktop.GeoClue2"
#define GEO_CLUE2_MANAGER_OBJECT_PATH "/org/freedesktop/GeoClue2/Manager"
#define GEO_CLUE2_MANAGER_IFACE "org.freedesktop.GeoClue2.Manager"
#define GEO_CLUE2_CLIENT_IFACE "org.freedesktop.GeoClue2.Client"
#define GEO_CLUE2_LOCATION_IFACE "org.freedesktop.GeoClue2.Location"

static GClueAccuracyLevel gclue_accuracy_level_from_string (const char *str);
static const char *       gclue_accuracy_level_to_string   (GClueAccuracyLevel level);

#define XDP_TYPE_LOCATION (xdp_location_get_type ())
G_DECLARE_FINAL_TYPE (XdpLocation,
                      xdp_location,
                      XDP, LOCATION,
                      XdpDbusLocationSkeleton)

struct _XdpLocation
{
  XdpDbusLocationSkeleton parent_instance;

  XdpContext *context; /* (unowned) (not nullable) */
  XdpDbusImplAccess *access_impl; /* (owned) (not nullable) */
  XdpDbusImplLockdown *lockdown_impl; /* (owned) (not nullable) */
  XdpSessionDexStore *sessions; /* (owned) (not nullable) */
};

static void xdp_location_iface_init (XdpDbusLocationIface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE (XdpLocation,
                               xdp_location,
                               XDP_DBUS_TYPE_LOCATION_SKELETON,
                               G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_LOCATION,
                                                      xdp_location_iface_init))

typedef enum _LocationSessionState
{
  LOCATION_SESSION_STATE_INIT,
  LOCATION_SESSION_STATE_STARTING,
  LOCATION_SESSION_STATE_STARTED,
  LOCATION_SESSION_STATE_CLOSED
} LocationSessionState;

#define XDP_TYPE_LOCATION_SESSION (xdp_location_session_get_type ())
G_DECLARE_FINAL_TYPE (XdpLocationSession,
                      xdp_location_session,
                      XDP, LOCATION_SESSION,
                      GObject)

typedef struct _LocationUpdateData LocationUpdateData;

struct _XdpLocationSession
{
  GObject parent_instance;

  XdpSessionDex *session; /* (owned) (not nullable) */

  LocationSessionState state;

  uint32_t distance_threshold;
  uint32_t time_threshold;
  GClueAccuracyLevel accuracy;

  LocationUpdateData *update_data; /* (owned) (nullable) */
  DexCancellable *cancellable; /* (owned) (not nullable) */
};

G_DEFINE_FINAL_TYPE (XdpLocationSession,
                     xdp_location_session,
                     G_TYPE_OBJECT)

typedef struct _LocationUpdateData
{
  int ref_count;
  gboolean stopped;

  XdpSessionDex *session; /* (owned) (not nullable) */
  GeoclueClient *client; /* (owned) (not nullable) */
  GeoclueClientSignalMonitor *monitor; /* (owned) (not nullable) */
} LocationUpdateData;

static LocationUpdateData *
location_update_data_new (XdpSessionDex *session,
                          GeoclueClient *client)
{
  LocationUpdateData *data;

  data = g_new0 (LocationUpdateData, 1);
  data->ref_count = 1;
  data->session = g_object_ref (session);
  data->client = g_object_ref (client);
  data->monitor =
    geoclue_client_signal_monitor_new (client,
                                       GEOCLUE_CLIENT_SIGNAL_LOCATION_UPDATED);

  return data;
}

static LocationUpdateData *
location_update_data_ref (LocationUpdateData *data)
{
  g_atomic_int_inc (&data->ref_count);
  return data;
}

static void
location_update_data_unref (LocationUpdateData *data)
{
  if (g_atomic_int_dec_and_test (&data->ref_count))
    {
      g_clear_object (&data->monitor);
      g_clear_object (&data->client);
      g_clear_object (&data->session);
      g_free (data);
    }
}

static void
location_update_data_stop (LocationUpdateData *data)
{
  if (data->stopped)
    return;

  data->stopped = TRUE;
  geoclue_client_signal_monitor_cancel (data->monitor);
  geoclue_client_call_stop (data->client, NULL, NULL, NULL);
}

static void
xdp_location_session_stop (XdpLocationSession *loc_session)
{
  loc_session->state = LOCATION_SESSION_STATE_CLOSED;

  dex_cancellable_cancel (loc_session->cancellable);

  if (loc_session->update_data)
    location_update_data_stop (loc_session->update_data);
}

static void
xdp_location_session_dispose (GObject *object)
{
  XdpLocationSession *loc_session = XDP_LOCATION_SESSION (object);

  xdp_location_session_stop (loc_session);
  g_clear_pointer (&loc_session->update_data, location_update_data_unref);
  dex_clear (&loc_session->cancellable);
  g_clear_object (&loc_session->session);

  G_OBJECT_CLASS (xdp_location_session_parent_class)->dispose (object);
}

static void
xdp_location_session_init (XdpLocationSession *loc_session)
{
}

static void
xdp_location_session_class_init (XdpLocationSessionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_location_session_dispose;
}

static void
on_session_closed (XdpSessionDex *session,
                   gpointer       user_data)
{
  XdpLocationSession *loc_session = XDP_LOCATION_SESSION (user_data);

  xdp_location_session_stop (loc_session);

  g_debug ("location session '%s' closed",
           xdp_session_dex_get_object_path (session));
}

static XdpLocationSession *
xdp_location_session_new (XdpSessionDex *session)
{
  XdpLocationSession *loc_session;

  loc_session = g_object_new (XDP_TYPE_LOCATION_SESSION, NULL);
  loc_session->session = g_object_ref (session);
  loc_session->distance_threshold = 0;
  loc_session->time_threshold = 0;
  loc_session->accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
  loc_session->cancellable = dex_cancellable_new ();

  g_signal_connect_object (session, "session-closed",
                           G_CALLBACK (on_session_closed),
                           loc_session,
                           G_CONNECT_DEFAULT);

  g_debug ("location session '%s' created",
           xdp_session_dex_get_object_path (session));

  return loc_session;
}

static DexFuture *
set_client_property (GeoclueClient *client,
                     const char    *name,
                     GVariant      *value)
{
  GDBusProxy *proxy = G_DBUS_PROXY (client);

  /* g_object_set() on the proxy is fire-and-forget */
  return dex_dbus_connection_call (g_dbus_proxy_get_connection (proxy),
                                   g_dbus_proxy_get_name (proxy),
                                   g_dbus_proxy_get_object_path (proxy),
                                   DBUS_DBUS_IFACE ".Properties",
                                   "Set",
                                   g_variant_new ("(ssv)",
                                                  GEO_CLUE2_CLIENT_IFACE,
                                                  name,
                                                  value),
                                   NULL,
                                   G_DBUS_CALL_FLAGS_NONE, -1);
}

static DexFuture *
location_update_loop (gpointer user_data)
{
  LocationUpdateData *data = user_data;
  XdpSessionDex *session = data->session;
  GeoclueClient *client = data->client;
  GeoclueClientSignalMonitor *monitor = data->monitor;
  GDBusConnection *system_bus = g_dbus_proxy_get_connection (G_DBUS_PROXY (client));
  XdpAppInfo *app_info = xdp_session_dex_get_app_info (session);

  for (;;)
    {
      g_autoptr(GeoclueClientLocationUpdatedSignal) signal = NULL;
      g_autoptr(GVariant) ret = NULL;
      g_autoptr(GVariant) dict = NULL;
      g_autoptr(GError) error = NULL;
      GDBusConnection *connection;

      signal = dex_await_boxed (
        geoclue_client_signal_monitor_next_location_updated (monitor),
        &error);
      if (!signal)
        break;

      g_debug ("GeoClue client ::LocationUpdated %s -> %s",
               signal->old, signal->new);

      if (g_strcmp0 (signal->new, "/") == 0)
        continue;

      ret = dex_await_variant (
        dex_dbus_connection_call (system_bus,
                                  GEO_CLUE2_BUS_NAME,
                                  signal->new,
                                  DBUS_DBUS_IFACE ".Properties",
                                  "GetAll",
                                  g_variant_new ("(s)", GEO_CLUE2_LOCATION_IFACE),
                                  G_VARIANT_TYPE ("(a{sv})"),
                                  G_DBUS_CALL_FLAGS_NONE, -1),
        &error);
      if (!ret)
        {
          if (g_error_matches (error, DEX_ERROR, DEX_ERROR_FIBER_CANCELLED))
            break;

          g_warning ("Failed to get location properties: %s", error->message);
          continue;
        }

      g_variant_get (ret, "(@a{sv})", &dict);

      connection =
        g_dbus_interface_skeleton_get_connection (G_DBUS_INTERFACE_SKELETON (session));
      if (!connection)
        break;

      if (!g_dbus_connection_emit_signal (connection,
                                          xdp_app_info_get_sender (app_info),
                                          DESKTOP_DBUS_PATH,
                                          LOCATION_DBUS_IFACE,
                                          "LocationUpdated",
                                          g_variant_new ("(o@a{sv})",
                                                         xdp_session_dex_get_object_path (session),
                                                         dict),
                                          &error))
        g_warning ("Failed to emit LocationUpdated signal: %s", error->message);
    }

  return dex_future_new_true ();
}

static gboolean
location_session_start (XdpLocationSession  *loc_session,
                        GError             **error)
{
  XdpSessionDex *session = loc_session->session;
  g_autoptr(GDBusConnection) system_bus = NULL;
  g_autoptr(GeoclueClient) client = NULL;
  g_autoptr(GVariant) ret = NULL;
  const char *client_id;

  system_bus = dex_await_object (dex_bus_get (G_BUS_TYPE_SYSTEM), error);
  if (!system_bus)
    return FALSE;

  ret = dex_await_variant (
    dex_dbus_connection_call (system_bus,
                              GEO_CLUE2_BUS_NAME,
                              GEO_CLUE2_MANAGER_OBJECT_PATH,
                              GEO_CLUE2_MANAGER_IFACE,
                              "GetClient",
                              NULL,
                              G_VARIANT_TYPE ("(o)"),
                              G_DBUS_CALL_FLAGS_NONE, -1),
    error);
  if (!ret)
    return FALSE;

  g_variant_get (ret, "(&o)", &client_id);

  client = dex_await_object (
    geoclue_client_proxy_new_future (system_bus,
                                     G_DBUS_PROXY_FLAGS_NONE,
                                     GEO_CLUE2_BUS_NAME,
                                     client_id),
    error);
  if (!client)
    return FALSE;

  g_debug ("location session '%s', GeoClue client '%s'",
           xdp_session_dex_get_object_path (session), client_id);
  g_debug ("location session '%s', distance-threshold %d, time-threshold %d, accuracy %s",
           xdp_session_dex_get_object_path (session),
           loc_session->distance_threshold,
           loc_session->time_threshold,
           gclue_accuracy_level_to_string (loc_session->accuracy));

  if (!dex_await (dex_future_all (
         set_client_property (client, "DesktopId",
                              g_variant_new_string ("xdg-desktop-portal")),
         set_client_property (client, "DistanceThreshold",
                              g_variant_new_uint32 (loc_session->distance_threshold)),
         set_client_property (client, "TimeThreshold",
                              g_variant_new_uint32 (loc_session->time_threshold)),
         set_client_property (client, "RequestedAccuracyLevel",
                              g_variant_new_uint32 (loc_session->accuracy)),
         NULL),
       error))
    return FALSE;

  if (loc_session->state == LOCATION_SESSION_STATE_CLOSED)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                           "Session closed");
      return FALSE;
    }

  loc_session->update_data = location_update_data_new (session, client);

  if (!dex_await (geoclue_client_call_start_future (client), error))
    {
      location_update_data_stop (loc_session->update_data);
      return FALSE;
    }

  if (loc_session->state == LOCATION_SESSION_STATE_CLOSED)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                           "Session closed");
      return FALSE;
    }

  g_debug ("GeoClue client '%s' started", client_id);

  dex_future_disown (
    dex_future_first (dex_scheduler_spawn (NULL, 0,
                                           location_update_loop,
                                           location_update_data_ref (loc_session->update_data),
                                           (GDestroyNotify) location_update_data_unref),
                      dex_ref (DEX_FUTURE (loc_session->cancellable)),
                      NULL));

  loc_session->state = LOCATION_SESSION_STATE_STARTED;
  g_debug ("location session '%s' started",
           xdp_session_dex_get_object_path (session));

  return TRUE;
}

/*** Permission handling ***/

/* We use a table named 'location' with a single row with ID 'location'.
 * The permissions string for each application entry consists of
 * the allowed accuracy and the last-use timestamp (using monotonic time)
 * Example:
 *
 * location
 *   location
 *     org.gnome.PortalTest   CITY,1234131441
 *     org.gnome.Todo         EXACT,00909313134
 *     org.gnome.Polari       NONE,0
 *
 * When no entry is found, we ask the user whether he wants to grant
 * access, and use EXACT as the accuracy.
 */

static struct { const char *name; GClueAccuracyLevel level; } accuracy_levels[] = {
  { "NONE", GCLUE_ACCURACY_LEVEL_NONE },
  { "COUNTRY", GCLUE_ACCURACY_LEVEL_COUNTRY },
  { "CITY", GCLUE_ACCURACY_LEVEL_CITY },
  { "NEIGHBORHOOD", GCLUE_ACCURACY_LEVEL_NEIGHBORHOOD },
  { "STREET", GCLUE_ACCURACY_LEVEL_STREET },
  { "EXACT", GCLUE_ACCURACY_LEVEL_EXACT }
};

static GClueAccuracyLevel
gclue_accuracy_level_from_string (const char *str)
{
  int i;

  for (i = 0; i < G_N_ELEMENTS (accuracy_levels); i++)
    {
      if (g_str_equal (accuracy_levels[i].name, str))
        return accuracy_levels[i].level;
    }

  g_warning ("Unknown accuracy level: %s", str);
  return GCLUE_ACCURACY_LEVEL_NONE;
}

static const char *
gclue_accuracy_level_to_string (GClueAccuracyLevel level)
{
  int i;

  for (i = 0; i < G_N_ELEMENTS (accuracy_levels); i++)
    {
      if (accuracy_levels[i].level == level)
        return accuracy_levels[i].name;
    }

  g_warning ("Unknown accuracy level: %d", level);
  return "NONE";
}

static gboolean
get_location_permissions (XdpAppInfo         *app_info,
                          GClueAccuracyLevel *accuracy,
                          int64_t            *last_used)
{
  g_auto(GStrv) perms = NULL;
  g_autoptr(GError) error = NULL;

  if (xdp_app_info_is_host (app_info))
    {
      /* unsandboxed */
      *accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
      *last_used = 0;
      return TRUE;
    }

  g_debug ("Getting location permissions for '%s'",
           xdp_app_info_get_id (app_info));

  perms = dex_await_boxed (xdp_permissions_get_future (app_info,
                                                       LOCATION_PERMISSION_TABLE,
                                                       LOCATION_PERMISSION_ID),
                           &error);
  if (perms == NULL)
    return FALSE;

  if (g_strv_length (perms) < 2)
    {
      g_warning ("Wrong permission format");
      return FALSE;
    }

  *accuracy = gclue_accuracy_level_from_string (perms[0]);
  *last_used = g_ascii_strtoll (perms[1], NULL, 10);

  g_debug ("got permission store accuracy: %s -> %d", perms[0], *accuracy);

  return TRUE;
}

static void
set_location_permissions (XdpAppInfo         *app_info,
                          GClueAccuracyLevel  accuracy,
                          int64_t             timestamp)
{
  g_autofree char *date = NULL;
  g_autoptr(GError) error = NULL;
  const char *permissions[3];

  date = g_strdup_printf ("%" G_GINT64_FORMAT, (gint64) timestamp);
  permissions[0] = gclue_accuracy_level_to_string (accuracy);
  permissions[1] = (const char *)date;
  permissions[2] = NULL;

  g_debug ("set permission store accuracy: %d -> %s", accuracy, permissions[0]);

  if (!dex_await (xdp_permissions_set_future (app_info,
                                              LOCATION_PERMISSION_TABLE,
                                              LOCATION_PERMISSION_ID,
                                              permissions),
                  &error))
    {
      g_warning ("Error updating permission store for %s: %s",
                 xdp_app_info_get_id (app_info),
                 error->message);
    }
}

static gboolean
validate_accuracy (const char  *key,
                   GVariant    *value,
                   GVariant    *options,
                   gpointer     user_data,
                   GError     **error)
{
  GClueAccuracyLevel *accuracy = user_data;

  switch (g_variant_get_uint32 (value))
    {
    case 0:
      *accuracy = GCLUE_ACCURACY_LEVEL_NONE;
      break;
    case 1:
      *accuracy = GCLUE_ACCURACY_LEVEL_COUNTRY;
      break;
    case 2:
      *accuracy = GCLUE_ACCURACY_LEVEL_CITY;
      break;
    case 3:
      *accuracy = GCLUE_ACCURACY_LEVEL_NEIGHBORHOOD;
      break;
    case 4:
      *accuracy = GCLUE_ACCURACY_LEVEL_STREET;
      break;
    case 5:
      *accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
      break;
    default:
      g_set_error_literal (error,
                           XDG_DESKTOP_PORTAL_ERROR,
                           XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                           "Invalid accuracy level");
      return FALSE;
    }

  return TRUE;
}

static const XdpOptionKey create_session_options[] = {
  { "session_handle_token", G_VARIANT_TYPE_STRING, NULL },
  { "distance-threshold", G_VARIANT_TYPE_UINT32, NULL },
  { "time-threshold", G_VARIANT_TYPE_UINT32, NULL },
  { "accuracy", G_VARIANT_TYPE_UINT32, validate_accuracy },
};

static gboolean
handle_create_session (XdpDbusLocation       *object,
                       GDBusMethodInvocation *invocation,
                       GVariant              *arg_options)
{
  XdpLocation *location = XDP_LOCATION (object);
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(XdpLocationSession) loc_session = NULL;
  g_autoptr(XdpSessionDex) session = NULL;
  g_autoptr(GError) error = NULL;
  g_auto(GVariantBuilder) options_builder =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  uint32_t distance_threshold = 0;
  uint32_t time_threshold = 0;
  GClueAccuracyLevel accuracy = GCLUE_ACCURACY_LEVEL_EXACT;

  if (xdp_dbus_impl_lockdown_get_disable_location (location->lockdown_impl))
    {
      g_debug ("Location services disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Location services disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!xdp_filter_options (arg_options, &options_builder,
                           create_session_options,
                           G_N_ELEMENTS (create_session_options),
                           &accuracy, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_variant_lookup (arg_options, "distance-threshold", "u", &distance_threshold);
  g_variant_lookup (arg_options, "time-threshold", "u", &time_threshold);

  session = dex_await_object (xdp_session_dex_new (location->context,
                                                   app_info,
                                                   G_DBUS_INTERFACE_SKELETON (object),
                                                   NULL,
                                                   arg_options),
                              &error);
  if (!session)
    {
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation),
                                              error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  loc_session = xdp_location_session_new (session);
  loc_session->distance_threshold = distance_threshold;
  loc_session->time_threshold = time_threshold;
  loc_session->accuracy = accuracy;

  xdp_session_dex_store_take_session (location->sessions,
                                      g_object_ref (loc_session));

  g_debug ("CreateSession new session '%s'",
           xdp_session_dex_get_object_path (session));

  xdp_dbus_location_complete_create_session (object,
                                             g_steal_pointer (&invocation),
                                             xdp_session_dex_get_object_path (session));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static const XdpOptionKey start_options[] = {
  { "handle_token", G_VARIANT_TYPE_STRING, NULL },
};

static gboolean
handle_start (XdpDbusLocation       *object,
              GDBusMethodInvocation *invocation,
              const char            *arg_session_handle,
              const char            *arg_parent_window,
              GVariant              *arg_options)
{
  XdpLocation *location = XDP_LOCATION (object);
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(XdpLocationSession) loc_session = NULL;
  g_autoptr(XdpRequestDex) request = NULL;
  g_autoptr(GError) error = NULL;
  g_auto(GVariantBuilder) options_builder =
    G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
  GClueAccuracyLevel accuracy;
  int64_t last_used = 0;
  gboolean have_permissions;

  if (xdp_dbus_impl_lockdown_get_disable_location (location->lockdown_impl))
    {
      g_debug ("Location services disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Location services disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!xdp_filter_options (arg_options, &options_builder,
                           start_options,
                           G_N_ELEMENTS (start_options),
                           NULL, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  loc_session = xdp_session_dex_store_lookup_session (location->sessions,
                                                      arg_session_handle,
                                                      app_info);
  if (!loc_session)
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_ACCESS_DENIED,
                                             "Invalid session");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  switch (loc_session->state)
    {
    case LOCATION_SESSION_STATE_INIT:
      break;
    case LOCATION_SESSION_STATE_STARTING:
    case LOCATION_SESSION_STATE_STARTED:
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_FAILED,
                                             "Can only start once");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    case LOCATION_SESSION_STATE_CLOSED:
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_FAILED,
                                             "Invalid session");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  loc_session->state = LOCATION_SESSION_STATE_STARTING;

  have_permissions = get_location_permissions (app_info, &accuracy, &last_used);

  request = dex_await_object (xdp_request_dex_new (location->context,
                                                   app_info,
                                                   G_DBUS_INTERFACE_SKELETON (object),
                                                   have_permissions ? NULL : G_DBUS_PROXY (location->access_impl),
                                                   arg_options),
                              &error);
  if (!request)
    {
      if (loc_session->state == LOCATION_SESSION_STATE_STARTING)
        loc_session->state = LOCATION_SESSION_STATE_INIT;
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation),
                                              error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!xdp_request_dex_export (request, &error))
    {
      if (loc_session->state == LOCATION_SESSION_STATE_STARTING)
        loc_session->state = LOCATION_SESSION_STATE_INIT;
      g_dbus_method_invocation_return_gerror (g_steal_pointer (&invocation),
                                              error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_location_complete_start (object,
                                    g_steal_pointer (&invocation),
                                    xdp_request_dex_get_object_path (request));

  if (!have_permissions)
    {
      const char *app_id = xdp_app_info_get_id (app_info);
      const char *app_name = xdp_app_info_get_app_display_name (app_info);
      GDesktopAppInfo *gappinfo = xdp_app_info_get_gappinfo (app_info);
      g_autoptr(XdpDbusImplAccessAccessDialogResult) access_result = NULL;
      g_auto(GVariantBuilder) access_opt_builder =
        G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
      g_autofree char *title = NULL;
      g_autofree char *subtitle = NULL;
      const char *body;

      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "deny_label", g_variant_new_string (_("Deny Access")));
      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "grant_label", g_variant_new_string (_("Grant Access")));
      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "icon", g_variant_new_string ("find-location-symbolic"));

      if (app_name)
        {
          title = g_strdup_printf (_("Allow %s to Access Your Location?"), app_name);

          if (gappinfo)
            subtitle = g_desktop_app_info_get_string (gappinfo, "X-Geoclue-Reason");

          if (!subtitle)
            subtitle = g_strdup_printf (_("%s wants to use your location"), app_name);
        }
      else
        {
          title = g_strdup (_("Allow Apps to Access Your Location?"));
          subtitle = g_strdup (_("An app wants to use your location"));
        }

      body = _("Location access can be changed at any time from the privacy settings");

      access_result = dex_await_boxed (
        dex_future_first (xdp_dbus_impl_access_call_access_dialog_future (
                            location->access_impl,
                            xdp_request_dex_get_object_path (request),
                            app_id,
                            arg_parent_window,
                            title,
                            subtitle,
                            body,
                            g_variant_builder_end (&access_opt_builder)),
                          dex_ref (DEX_FUTURE (loc_session->cancellable)),
                          NULL),
        &error);
      if (!access_result)
        {
          if (!g_error_matches (error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            {
              g_dbus_error_strip_remote_error (error);
              g_warning ("Failed to show access dialog: %s", error->message);
            }

          xdp_session_dex_store_close_session (location->sessions, loc_session);
          return G_DBUS_METHOD_INVOCATION_HANDLED;
        }

      if (access_result->response == 0)
        {
          accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
        }
      else if (access_result->response == 1)
        {
          accuracy = GCLUE_ACCURACY_LEVEL_NONE;
        }
      else
        {
          /* a dismissed dialog is not a denial */
          xdp_request_dex_emit_response (request,
                                         XDG_DESKTOP_PORTAL_RESPONSE_OTHER,
                                         NULL);
          xdp_session_dex_store_close_session (location->sessions, loc_session);
          return G_DBUS_METHOD_INVOCATION_HANDLED;
        }
    }

  if (loc_session->state == LOCATION_SESSION_STATE_CLOSED)
    {
      xdp_session_dex_store_close_session (location->sessions, loc_session);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (accuracy != GCLUE_ACCURACY_LEVEL_NONE)
    last_used = g_get_monotonic_time ();

  set_location_permissions (app_info, accuracy, last_used);

  if (accuracy == GCLUE_ACCURACY_LEVEL_NONE)
    {
      xdp_request_dex_emit_response (request,
                                     XDG_DESKTOP_PORTAL_RESPONSE_CANCELLED,
                                     NULL);
      xdp_session_dex_store_close_session (location->sessions, loc_session);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (accuracy < loc_session->accuracy)
    {
      g_debug ("Lowering requested accuracy from %s to %s",
               gclue_accuracy_level_to_string (loc_session->accuracy),
               gclue_accuracy_level_to_string (accuracy));
      loc_session->accuracy = accuracy;
    }

  if (xdp_request_dex_is_closed (request))
    {
      xdp_session_dex_store_close_session (location->sessions, loc_session);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!location_session_start (loc_session, &error))
    {
      g_warning ("Failed to start location session: %s", error->message);
      xdp_session_dex_store_close_session (location->sessions, loc_session);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_request_dex_emit_response (request,
                                 XDG_DESKTOP_PORTAL_RESPONSE_SUCCESS,
                                 NULL);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static void
xdp_location_iface_init (XdpDbusLocationIface *iface)
{
  iface->handle_create_session = handle_create_session;
  iface->handle_start = handle_start;
}

static void
xdp_location_dispose (GObject *object)
{
  XdpLocation *location = XDP_LOCATION (object);

  g_clear_object (&location->sessions);
  g_clear_object (&location->access_impl);
  g_clear_object (&location->lockdown_impl);

  G_OBJECT_CLASS (xdp_location_parent_class)->dispose (object);
}

static void
xdp_location_init (XdpLocation *location)
{
}

static void
xdp_location_class_init (XdpLocationClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_location_dispose;
}

static XdpLocation *
xdp_location_new (XdpContext          *context,
                  XdpDbusImplAccess   *access_impl,
                  XdpDbusImplLockdown *lockdown_impl)
{
  XdpLocation *location;

  location = g_object_new (XDP_TYPE_LOCATION, NULL);
  location->context = context;
  location->access_impl = g_object_ref (access_impl);
  location->lockdown_impl = g_object_ref (lockdown_impl);
  location->sessions = xdp_session_dex_store_new_wrapped (XdpLocationSession,
                                                          session,
                                                          g_object_ref,
                                                          g_object_unref);

  g_dbus_proxy_set_default_timeout (G_DBUS_PROXY (location->access_impl), G_MAXINT);

  xdp_dbus_location_set_version (XDP_DBUS_LOCATION (location), 1);

  return location;
}

DexFuture *
init_location (gpointer user_data)
{
  XdpContext *context = XDP_CONTEXT (user_data);
  g_autoptr(XdpLocation) location = NULL;
  XdpDbusImplAccess *access_impl;
  XdpDbusImplLockdown *lockdown_impl;

  access_impl = xdp_context_get_access_impl (context);
  if (access_impl == NULL)
    {
      g_warning ("The location portal requires an access impl");
      return dex_future_new_false ();
    }

  lockdown_impl = xdp_context_get_lockdown_impl (context);

  location = xdp_location_new (context, access_impl, lockdown_impl);

  xdp_context_take_and_export_portal (context,
                                      G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&location)),
                                      XDP_ENTITLEMENT_LOCATION,
                                      XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER);

  return dex_future_new_true ();
}
