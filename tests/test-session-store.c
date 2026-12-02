/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "xdp-app-info-registry.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-session-dex.h"

typedef struct
{
  GObject parent_instance;
  XdpSessionDex *session;
} SessionWrapper;

typedef GObjectClass SessionWrapperClass;

static GType session_wrapper_get_type (void);
G_DEFINE_TYPE (SessionWrapper, session_wrapper, G_TYPE_OBJECT)

static void
session_wrapper_dispose (GObject *object)
{
  SessionWrapper *wrapper = (SessionWrapper *) object;

  if (wrapper->session && !xdp_session_dex_is_closed (wrapper->session))
    {
      xdp_session_dex_close (wrapper->session);
      g_signal_emit_by_name (wrapper->session, "session-closed");
    }

  g_clear_object (&wrapper->session);
  G_OBJECT_CLASS (session_wrapper_parent_class)->dispose (object);
}

static void
session_wrapper_class_init (SessionWrapperClass *klass)
{
  klass->dispose = session_wrapper_dispose;
}

static void
session_wrapper_init (SessionWrapper *wrapper)
{
}

static SessionWrapper *
session_wrapper_new (XdpSessionDex *session)
{
  SessionWrapper *wrapper = g_object_new (session_wrapper_get_type (), NULL);

  wrapper->session = g_object_ref (session);
  return wrapper;
}

static gboolean
capture_invocation (XdpDbusSession        *skeleton,
                    GDBusMethodInvocation *invocation,
                    gpointer               user_data)
{
  GDBusMethodInvocation **out = user_data;

  *out = g_object_ref (invocation);
  xdp_dbus_session_complete_close (skeleton, invocation);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static const GValue *
wait_for_future (DexFuture *future)
{
  g_autoptr(GError) error = NULL;
  const GValue *value;

  while (dex_future_is_pending (future))
    g_main_context_iteration (NULL, TRUE);
  value = dex_future_get_value (future, &error);
  g_assert_no_error (error);
  return value;
}

static XdpSessionDex *
create_session (XdpContext *context)
{
  XdpAppInfoRegistry *registry = xdp_context_get_app_info_registry (context);
  g_autoptr(GDBusConnection) connection = NULL;
  g_autoptr(XdpDbusSession) skeleton = xdp_dbus_session_skeleton_new ();
  g_autoptr(GDBusMethodInvocation) invocation = NULL;
  g_autoptr(DexFuture) close_call = NULL;
  g_autoptr(DexFuture) app_info_future = NULL;
  g_autoptr(DexFuture) session_future = NULL;
  g_autoptr(GVariant) options = NULL;
  g_autoptr(GError) error = NULL;
  XdpAppInfo *app_info;
  XdpSessionDex *session;

  connection = g_bus_get_sync (G_BUS_TYPE_SESSION, NULL, &error);
  g_assert_no_error (error);
  g_dbus_interface_skeleton_export (G_DBUS_INTERFACE_SKELETON (skeleton),
                                    connection, "/test", &error);
  g_assert_no_error (error);
  g_signal_connect (skeleton, "handle-close",
                    G_CALLBACK (capture_invocation), &invocation);
  close_call = dex_dbus_connection_call (connection, g_dbus_connection_get_unique_name (connection),
                                         "/test", "org.freedesktop.portal.Session", "Close",
                                         NULL, G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_NONE, -1);
  wait_for_future (close_call);
  g_assert_nonnull (invocation);

  app_info_future = xdp_app_info_registry_ensure_future (registry, invocation);
  app_info = g_value_get_object (wait_for_future (app_info_future));
  options = g_variant_ref_sink (g_variant_new_array (G_VARIANT_TYPE ("{sv}"), NULL, 0));
  session_future = xdp_session_dex_new (context, app_info,
                                        G_DBUS_INTERFACE_SKELETON (skeleton),
                                        NULL, options);
  session = g_value_dup_object (wait_for_future (session_future));
  g_dbus_interface_skeleton_unexport (G_DBUS_INTERFACE_SKELETON (skeleton));
  return session;
}

static void
test_lookup_until_app_info_removed (gconstpointer wrapped)
{
  g_autoptr(XdpContext) context = xdp_context_new (FALSE, NULL);
  g_autoptr(XdpSessionDex) session = create_session (context);
  g_autoptr(XdpSessionDexStore) store = NULL;
  XdpAppInfo *app_info = xdp_session_dex_get_app_info (session);
  const char *path = xdp_session_dex_get_object_path (session);
  GObject *entry;

  if (GPOINTER_TO_INT (wrapped))
    {
      store = xdp_session_dex_store_new_wrapped (SessionWrapper, session);
      entry = G_OBJECT (session_wrapper_new (session));
    }
  else
    {
      store = xdp_session_dex_store_new ();
      entry = g_object_ref (G_OBJECT (session));
    }

  xdp_session_dex_store_take_session (store, entry);
  g_assert_true (xdp_session_dex_store_lookup_session (store, path, app_info) == entry);
  g_assert_true (xdp_session_dex_store_lookup_session (store, path, NULL) == entry);

  g_signal_emit_by_name (xdp_context_get_app_info_registry (context), "removed", app_info);
  g_assert_null (xdp_session_dex_store_lookup_session (store, path, app_info));
}

static void
test_session_closed_during_store_dispose (void)
{
  g_autoptr(XdpContext) context = xdp_context_new (FALSE, NULL);
  g_autoptr(XdpSessionDex) session = create_session (context);
  g_autoptr(XdpSessionDexStore) store =
    xdp_session_dex_store_new_wrapped (SessionWrapper, session);

  xdp_session_dex_store_take_session (store, session_wrapper_new (session));
  g_assert_false (xdp_session_dex_is_closed (session));
  g_clear_object (&store);
  g_assert_true (xdp_session_dex_is_closed (session));
}

int
main (int argc, char **argv)
{
  g_autoptr(GTestDBus) bus = NULL;
  int result;

  g_test_init (&argc, &argv, NULL);
  bus = g_test_dbus_new (G_TEST_DBUS_NONE);
  g_test_dbus_up (bus);
  dex_init ();
  g_test_add_data_func ("/session-store/lookup-until-app-info-removed/direct",
                        GINT_TO_POINTER (FALSE), test_lookup_until_app_info_removed);
  g_test_add_data_func ("/session-store/lookup-until-app-info-removed/wrapped",
                        GINT_TO_POINTER (TRUE), test_lookup_until_app_info_removed);
  g_test_add_func ("/session-store/closed-during-dispose", test_session_closed_during_store_dispose);
  result = g_test_run ();
  g_test_dbus_down (bus);
  return result;
}
