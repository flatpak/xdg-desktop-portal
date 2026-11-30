/*
 * Copyright © 2018 Red Hat, Inc
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library. If not, see <http://www.gnu.org/licenses/>.
 *
 * Authors:
 *       Matthias Clasen <mclasen@redhat.com>
 */

#include "config.h"

#include "location.h"

#include <string.h>

#include <geoclue.h>
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>
#include <glib/gi18n.h>

#include "geoclue-dbus.h"
#include "xdp-context.h"
#include "xdp-dbus.h"
#include "xdp-permissions.h"
#include "xdp-portal-config.h"
#include "xdp-request.h"
#include "xdp-session.h"
#include "xdp-utils.h"

#define GEO_CLUE2_BUS_NAME "org.freedesktop.GeoClue2"
#define GEO_CLUE2_MANAGER_OBJECT_PATH "/org/freedesktop/GeoClue2/Manager"
#define GEO_CLUE2_MANAGER_IFACE "org.freedesktop.GeoClue2.Manager"
#define GEO_CLUE2_LOCATION_IFACE "org.freedesktop.GeoClue2.Location"

static GClueAccuracyLevel gclue_accuracy_level_from_string (const char *str);
static const char *       gclue_accuracy_level_to_string   (GClueAccuracyLevel level);

static GQuark quark_request_session;

/*** Location boilerplace ***/

typedef struct
{
  XdpDbusLocationSkeleton parent_instance;

  XdpContext *context;
  XdpDbusImplAccess *access_impl;
  XdpDbusImplLockdown *lockdown_impl;
} Location;

typedef struct
{
  XdpDbusLocationSkeletonClass parent_class;
} LocationClass;

GType location_get_type (void);
static void location_iface_init (XdpDbusLocationIface *iface);

G_DEFINE_TYPE_WITH_CODE (Location, location, XDP_DBUS_TYPE_LOCATION_SKELETON,
                         G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_LOCATION, location_iface_init));

G_DEFINE_AUTOPTR_CLEANUP_FUNC (Location, g_object_unref)

/*** Location session boilerplace ***/

typedef enum {
  LOCATION_SESSION_STATE_INIT,
  LOCATION_SESSION_STATE_STARTING,
  LOCATION_SESSION_STATE_STARTED,
  LOCATION_SESSION_STATE_CLOSED
} LocationSessionState;

typedef struct
{
  XdpSession parent;

  LocationSessionState state;

  guint distance_threshold;
  guint time_threshold;
  guint accuracy;

  GeoclueClient *client;
  gulong location_updated_id;
} LocationSession;

typedef struct
{
  XdpSessionClass parent_class;
} LocationSessionClass;

GType location_session_get_type (void);

G_DEFINE_TYPE (LocationSession, location_session, xdp_session_get_type ())

G_DEFINE_AUTOPTR_CLEANUP_FUNC (LocationSession, g_object_unref)

G_GNUC_UNUSED static inline LocationSession *
LOCATION_SESSION (gpointer ptr)
{
  return G_TYPE_CHECK_INSTANCE_CAST (ptr, location_session_get_type (), LocationSession);
}

G_GNUC_UNUSED static inline gboolean
IS_LOCATION_SESSION (gpointer ptr)
{
  return G_TYPE_CHECK_INSTANCE_TYPE (ptr, location_session_get_type ());
}

static void
location_session_init (LocationSession *session)
{
  session->distance_threshold = 0;
  session->time_threshold = 0;
  session->accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
}

static void
location_session_close (XdpSession *session)
{
  LocationSession *loc_session = LOCATION_SESSION (session);

  loc_session->state = LOCATION_SESSION_STATE_CLOSED;

  if (loc_session->client)
    {
      g_clear_signal_handler (&loc_session->location_updated_id,
                              loc_session->client);
      geoclue_client_call_stop (loc_session->client, NULL, NULL, NULL);
    }

  g_debug ("location session '%s' closed", session->id);
}

static void
location_session_finalize (GObject *object)
{
  LocationSession *loc_session = LOCATION_SESSION (object);

  if (loc_session->client)
    g_clear_signal_handler (&loc_session->location_updated_id,
                            loc_session->client);
  g_clear_object (&loc_session->client);

  G_OBJECT_CLASS (location_session_parent_class)->finalize (object);
}

static void
location_session_class_init (LocationSessionClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);
  XdpSessionClass *session_class = (XdpSessionClass *)klass;

  object_class->finalize = location_session_finalize;

  session_class->close = location_session_close;
}

static LocationSession *
location_session_new (Location               *location,
                      GVariant               *options,
                      GDBusMethodInvocation  *invocation,
                      GError                **error)
{
  GDBusConnection *connection = g_dbus_method_invocation_get_connection (invocation);
  const gchar *sender = g_dbus_method_invocation_get_sender (invocation);
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  XdpSession *session;

  session = g_initable_new (location_session_get_type (), NULL, error,
                            "context", location->context,
                            "sender", sender,
                            "app-id", xdp_app_info_get_id (app_info),
                            "token", lookup_session_token (options),
                            "connection", connection,
                            NULL);

  if (session)
    g_debug ("location session '%s' created", session->id);

  return (LocationSession*)session;
}

/*** GeoClue integration ***/

static void
on_location_updated (GeoclueClient *client,
                     const char    *old_location,
                     const char    *new_location,
                     gpointer       data)
{
  XdpSession *session = data;
  g_autoptr(GVariant) ret = NULL;
  g_autoptr(GError) error = NULL;
  g_autoptr(GVariant) dict = NULL;

  g_debug ("GeoClue client ::LocationUpdated %s -> %s\n",  old_location, new_location);

  if (g_strcmp0 (new_location, "/") == 0)
    return;

  ret = g_dbus_connection_call_sync (g_dbus_proxy_get_connection (G_DBUS_PROXY (client)),
                                     GEO_CLUE2_BUS_NAME,
                                     new_location,
                                     DBUS_DBUS_IFACE ".Properties",
                                     "GetAll",
                                     g_variant_new ("(s)", GEO_CLUE2_LOCATION_IFACE),
                                     G_VARIANT_TYPE ("(a{sv})"),
                                     0, -1, NULL, &error);
  if (ret == NULL)
    {
      g_warning ("Failed to get location properties: %s", error->message);
      return;
    }

  g_variant_get (ret, "(@a{sv})", &dict);

  if (!g_dbus_connection_emit_signal (session->connection,
                                      session->sender,
                                      DESKTOP_DBUS_PATH,
                                      LOCATION_DBUS_IFACE,
                                      "LocationUpdated",
                                      g_variant_new ("(o@a{sv})", session->id, dict),
                                      &error))
    {
      g_warning ("Failed to emit LocationUpdated signal: %s", error->message);
    }
}

void
set_geoclue_client_prop (GeoclueClient *client,
                         const char *property,
                         GVariant *value)
{
  g_autoptr(GVariant) client_prop = NULL;
  g_autoptr (GVariant) result = NULL;

  client_prop = g_variant_ref_sink (g_variant_new ("(ssv)",
                                                   "org.freedesktop.GeoClue2.Client",
                                                   property,
                                                   value));
  result = g_dbus_proxy_call_sync (G_DBUS_PROXY (client),
                                   "org.freedesktop.DBus.Properties.Set",
                                   client_prop,
                                   G_DBUS_CALL_FLAGS_NONE,
                                   -1, NULL, NULL);
}

static gboolean
location_session_start (LocationSession *loc_session)
{
  g_autoptr(GDBusConnection) system_bus = NULL;
  g_autoptr(GVariant) ret = NULL;
  g_autoptr(GError) error = NULL;
  char *client_id;

  /* FIXME: this is all ugly and sync */

  system_bus = g_bus_get_sync (G_BUS_TYPE_SYSTEM, NULL, NULL);
  ret = g_dbus_connection_call_sync (system_bus,
                                     GEO_CLUE2_BUS_NAME,
                                     GEO_CLUE2_MANAGER_OBJECT_PATH,
                                     GEO_CLUE2_MANAGER_IFACE,
                                     "GetClient",
                                     NULL,
                                     G_VARIANT_TYPE ("(o)"),
                                     0, -1, NULL, &error);
  if (ret == NULL)
    {
      g_warning ("Failed to get GeoClue client: %s", error->message);
      loc_session->state = LOCATION_SESSION_STATE_CLOSED;
      return FALSE;
    }

  g_variant_get (ret, "(&o)", &client_id);

  loc_session->client = geoclue_client_proxy_new_sync (system_bus,
                                                       G_DBUS_PROXY_FLAGS_NONE,
                                                       GEO_CLUE2_BUS_NAME,
                                                       client_id,
                                                       NULL,
                                                       &error);
  if (loc_session->client == NULL)
    {
      g_warning ("Failed to get GeoClue client: %s", error->message);
      loc_session->state = LOCATION_SESSION_STATE_CLOSED;
      return FALSE;
    }

  g_debug ("location session '%s', GeoClue client '%s'", ((XdpSession*)loc_session)->id, client_id);
  g_debug ("location session '%s', distance-threshold %d, time-threshold %d, accuracy %s",
           XDP_SESSION (loc_session)->id,
           loc_session->distance_threshold,
           loc_session->time_threshold,
           gclue_accuracy_level_to_string (loc_session->accuracy));

  set_geoclue_client_prop (loc_session->client,
                           "DesktopId",
                           g_variant_new_string ("xdg-desktop-portal"));
  set_geoclue_client_prop (loc_session->client,
                           "DistanceThreshold",
                           g_variant_new_uint32 (loc_session->distance_threshold));
  set_geoclue_client_prop (loc_session->client,
                           "TimeThreshold",
                           g_variant_new_uint32 (loc_session->time_threshold));
  set_geoclue_client_prop (loc_session->client,
                           "RequestedAccuracyLevel",
                           g_variant_new_uint32 (loc_session->accuracy));

  loc_session->location_updated_id =
    g_signal_connect_object (loc_session->client, "location-updated",
                             G_CALLBACK (on_location_updated),
                             loc_session,
                             G_CONNECT_DEFAULT);

  if (!geoclue_client_call_start_sync (loc_session->client, NULL, &error))
    {
      g_warning ("Starting GeoClue client failed: %s", error->message);
      loc_session->state = LOCATION_SESSION_STATE_CLOSED;
      g_clear_signal_handler (&loc_session->location_updated_id,
                              loc_session->client);
      g_clear_object (&loc_session->client);
      return FALSE;
    }

  g_debug ("GeoClue client '%s' started", client_id);

  loc_session->state = LOCATION_SESSION_STATE_STARTED;
  g_debug ("location session '%s' started", ((XdpSession*)loc_session)->id);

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
get_location_permissions (XdpAppInfo *app_info,
                          GClueAccuracyLevel *accuracy,
                          gint64 *last_used)
{
  g_auto(GStrv) perms = NULL;

  if (xdp_app_info_is_host (app_info))
    {
      /* unsandboxed */
      *accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
      *last_used = 0;
      return TRUE;
    }

  g_debug ("Getting location permissions for '%s'",
           xdp_app_info_get_id (app_info));

  perms = xdp_get_permissions_sync (app_info,
                                    LOCATION_PERMISSION_TABLE,
                                    LOCATION_PERMISSION_ID);

  if (perms == NULL)
    return FALSE;

  if (g_strv_length ((char **)perms) < 2)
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
set_location_permissions (XdpAppInfo *app_info,
                          GClueAccuracyLevel accuracy,
                          gint64 timestamp)
{
  g_autofree char *date = NULL;
  const char *permissions[3];

  date = g_strdup_printf ("%" G_GINT64_FORMAT, timestamp);
  permissions[0] = gclue_accuracy_level_to_string (accuracy);
  permissions[1] = (const char *)date;
  permissions[2] = NULL;

  g_debug ("set permission store accuracy: %d -> %s", accuracy, permissions[0]);

  xdp_set_permissions_sync (app_info,
                            LOCATION_PERMISSION_TABLE,
                            LOCATION_PERMISSION_ID,
                            permissions);
}

/*** CreateSession ***/

static gboolean
handle_create_session (XdpDbusLocation *object,
                       GDBusMethodInvocation *invocation,
                       GVariant *arg_options)
{
  Location *location = (Location *) object;
  g_autoptr(GError) error = NULL;
  LocationSession *loc_session;
  XdpSession *session;
  guint threshold;
  guint accuracy;

  if (xdp_dbus_impl_lockdown_get_disable_location (location->lockdown_impl))
    {
      g_debug ("Location services disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Location services disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  loc_session = location_session_new (location, arg_options, invocation, &error);
  if (!loc_session)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session = XDP_SESSION (loc_session);

  if (g_variant_lookup (arg_options, "distance-threshold", "u", &threshold))
    loc_session->distance_threshold = threshold;
  if (g_variant_lookup (arg_options, "time-threshold", "u", &threshold))
    loc_session->time_threshold = threshold;
  if (g_variant_lookup (arg_options, "accuracy", "u", &accuracy))
    {
      if (accuracy == 0)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_NONE;
      else if (accuracy == 1)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_COUNTRY;
      else if (accuracy == 2)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_CITY;
      else if (accuracy == 3)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_NEIGHBORHOOD;
      else if (accuracy == 4)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_STREET;
      else if (accuracy == 5)
        loc_session->accuracy = GCLUE_ACCURACY_LEVEL_EXACT;
      else
        {
          g_dbus_method_invocation_return_error (invocation,
                                                 XDG_DESKTOP_PORTAL_ERROR,
                                                 XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                                 "Invalid accuracy level");
          return G_DBUS_METHOD_INVOCATION_HANDLED;
        }
    }

  if (!xdp_session_export (session, &error))
    {
       g_warning ("Failed to export session: %s", error->message);
       xdp_session_close (session, FALSE);
    }
  else
    {
      g_debug ("CreateSession new session '%s'",  session->id);
      xdp_session_register (session);
    }

  xdp_dbus_location_complete_create_session (object, invocation, session->id);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

/*** Start ***/

static void
handle_start_in_thread_func (GTask *task,
                             gpointer source_object,
                             gpointer task_data,
                             GCancellable *cancellable)
{
  Location *location = (Location *) source_object;
  XdpRequest *request = XDP_REQUEST (task_data);
  const char *parent_window;
  gint64 last_used = 0;
  guint response = 2;
  XdpSession *session;
  LocationSession *loc_session;
  GClueAccuracyLevel accuracy;

  REQUEST_AUTOLOCK (request);

  session = g_object_get_qdata (G_OBJECT (request), quark_request_session);
  SESSION_AUTOLOCK_UNREF (g_object_ref (session));
  g_object_set_qdata (G_OBJECT (request), quark_request_session, NULL);
  loc_session = LOCATION_SESSION (session);

  parent_window = (const char *)g_object_get_data (G_OBJECT (request), "parent-window");

  if (!get_location_permissions (request->app_info, &accuracy, &last_used))
    {
      const char *app_id = xdp_app_info_get_id (request->app_info);
      const char *app_name = xdp_app_info_get_app_display_name (request->app_info);
      GDesktopAppInfo *app_info = xdp_app_info_get_gappinfo (request->app_info);
      guint access_response = 2;
      g_autoptr(GVariant) access_results = NULL;
      g_autoptr(XdpDbusImplRequest) impl_request = NULL;
      g_auto(GVariantBuilder) access_opt_builder =
        G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);
      g_autofree char *title = NULL;
      g_autofree char *subtitle = NULL;
      const char *body;
      g_autoptr(GError) error = NULL;

      impl_request = xdp_dbus_impl_request_proxy_new_sync (
        g_dbus_proxy_get_connection (G_DBUS_PROXY (location->access_impl)),
        G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
        g_dbus_proxy_get_name (G_DBUS_PROXY (location->access_impl)),
        request->id,
        NULL, NULL);

      xdp_request_set_impl_request (request, impl_request);

      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "deny_label", g_variant_new_string (_("Deny Access")));
      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "grant_label", g_variant_new_string (_("Grant Access")));
      g_variant_builder_add (&access_opt_builder, "{sv}",
                             "icon", g_variant_new_string ("find-location-symbolic"));

      if (app_name)
        {
          title = g_strdup_printf (_("Allow %s to Access Your Location?"), app_name);

          if (app_info)
            {
              subtitle = g_desktop_app_info_get_string (G_DESKTOP_APP_INFO (app_info),
                                                        "X-Geoclue-Reason");
            }

          if (!subtitle)
            {
              subtitle = g_strdup_printf (_("%s wants to use your location"),
                                          app_name);
            }
        }
      else
        {
          title = g_strdup (_("Allow Apps to Access Your Location?"));
          subtitle = g_strdup (_("An app wants to use your location"));
        }

      body = _("Location access can be changed at any time from the privacy settings");

      if (!xdp_dbus_impl_access_call_access_dialog_sync (location->access_impl,
                                                         request->id,
                                                         app_id,
                                                         parent_window,
                                                         title,
                                                         subtitle,
                                                         body,
                                                         g_variant_builder_end (&access_opt_builder),
                                                         &access_response,
                                                         &access_results,
                                                         NULL,
                                                         &error))
        {
          g_warning ("Failed to show access dialog: %s", error->message);
          goto out;
        }

      xdp_request_set_impl_request (request, NULL);

      accuracy = (access_response == 0) ? GCLUE_ACCURACY_LEVEL_EXACT : GCLUE_ACCURACY_LEVEL_NONE;
    }

  if (accuracy != GCLUE_ACCURACY_LEVEL_NONE)
    last_used = g_get_monotonic_time ();

  set_location_permissions (request->app_info, accuracy, last_used);

  if (accuracy == GCLUE_ACCURACY_LEVEL_NONE)
    {
      response = 1;
      goto out;
    }

  if (accuracy < loc_session->accuracy)
    {
      g_debug ("Lowering requested accuracy from %s to %s",
               gclue_accuracy_level_to_string (loc_session->accuracy),
               gclue_accuracy_level_to_string (accuracy));
      loc_session->accuracy = accuracy;
    }

  if (location_session_start (loc_session))
    response = 0;
  else
    response = 2;

out:
  if (request->exported)
    {
      g_auto(GVariantBuilder) opt_builder =
        G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE_VARDICT);

      g_debug ("sending response: %d", response);
      xdp_dbus_request_emit_response (XDP_DBUS_REQUEST (request),
                                      response,
                                      g_variant_builder_end (&opt_builder));
      xdp_request_unexport (request);
    }  

  if (response != 0)
    {
       g_debug ("closing session");
       xdp_session_close (session, FALSE);
    }
}

static gboolean
handle_start (XdpDbusLocation *object,
              GDBusMethodInvocation *invocation,
              const char *arg_session_handle,
              const char *arg_parent_window,
              GVariant *arg_options)
{
  Location *location = (Location *) object;
  XdpRequest *request = xdp_request_from_invocation (invocation);
  XdpSession *session;
  LocationSession *loc_session;
  g_autoptr(GTask) task = NULL;

  if (xdp_dbus_impl_lockdown_get_disable_location (location->lockdown_impl))
    {
      g_debug ("Location services disabled");
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_NOT_ALLOWED,
                                             "Location services disabled");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  REQUEST_AUTOLOCK (request);

  session = xdp_session_from_request (arg_session_handle, request);
  if (!session)
    {
      g_dbus_method_invocation_return_error (invocation,
                                             G_DBUS_ERROR,
                                             G_DBUS_ERROR_ACCESS_DENIED,
                                             "Invalid session");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  SESSION_AUTOLOCK_UNREF (session);

  loc_session = LOCATION_SESSION (session);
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

  xdp_request_export (request, g_dbus_method_invocation_get_connection (invocation));

  g_object_set_data_full (G_OBJECT (request), "parent-window", g_strdup (arg_parent_window), g_free);

  g_object_set_qdata_full (G_OBJECT (request),
                           quark_request_session,
                           g_object_ref (session),
                           g_object_unref);

  loc_session->state = LOCATION_SESSION_STATE_STARTING;

  xdp_dbus_location_complete_start (object, invocation, request->id);

  task = g_task_new (location, NULL, NULL, NULL);
  g_task_set_source_tag (task, handle_start);
  g_task_set_task_data (task, g_object_ref (request), g_object_unref);
  g_task_run_in_thread (task, handle_start_in_thread_func);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

/************/

static void
location_iface_init (XdpDbusLocationIface *iface)
{
  iface->handle_create_session = handle_create_session;
  iface->handle_start = handle_start;
}

static void
location_dispose (GObject *object)
{
  Location *location = (Location *) object;

  g_clear_object (&location->access_impl);
  g_clear_object (&location->lockdown_impl);

  G_OBJECT_CLASS (location_parent_class)->dispose (object);
}

static void
location_init (Location *location)
{
}

static void
location_class_init (LocationClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = location_dispose;

  quark_request_session = g_quark_from_static_string ("-xdp-request-location-session");
}

static Location *
location_new (XdpContext          *context,
              XdpDbusImplAccess   *access_impl,
              XdpDbusImplLockdown *lockdown_impl)
{
  Location *location;

  location = g_object_new (location_get_type (), NULL);
  location->context = context;
  location->access_impl = g_object_ref (access_impl);
  location->lockdown_impl = g_object_ref (lockdown_impl);

  xdp_dbus_location_set_version (XDP_DBUS_LOCATION (location), 1);

  return location;
}

void
init_location (XdpContext *context)
{
  g_autoptr(Location) location = NULL;
  XdpDbusImplAccess *access_impl;
  XdpDbusImplLockdown *lockdown_impl;

  access_impl = xdp_context_get_access_impl (context);
  if (access_impl == NULL)
    {
      g_warning ("The location portal requires an access impl");
      return;
    }

  lockdown_impl = xdp_context_get_lockdown_impl (context);

  location = location_new (context, access_impl, lockdown_impl);

  xdp_context_take_and_export_portal (context,
                                      G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&location)),
                                      XDP_CONTEXT_EXPORT_FLAGS_NONE);
}
