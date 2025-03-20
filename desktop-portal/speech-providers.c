/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "speech-providers.h"

#include <gio/gdesktopappinfo.h>

#include "speech-provider-dbus.h"
#include "xdp-utils.h"

#define PROVIDER_INTERFACE "org.freedesktop.Speech.Provider"
#define PROVIDER_INIT_MAX_MSEC 5000

typedef struct _XdpSpeechProvider
{
  GObject parent;

  char                *bus_name;     /* (owned) */
  char                *obj_path;     /* (owned) */
  GDBusConnection     *connection;   /* (unowned) */
  GCancellable        *cancellable;  /* (owned) */
  SpeechProviderProxy *proxy;        /* (owned) (nullable) */
  GVariant            *voices;       /* (owned) (nullable) */
  GVariant            *name;         /* (owned) (nullable) */
} XdpSpeechProvider;

G_DEFINE_FINAL_TYPE (XdpSpeechProvider,
                     xdp_speech_provider,
                     G_TYPE_OBJECT)

enum
{
  VOICES_CHANGED,
  N_PROVIDER_SIGNALS,
};

static unsigned int provider_signals[N_PROVIDER_SIGNALS] = { 0 };

static DexFuture *ensure_active (XdpSpeechProvider *self);

static GVariant *
voices_from_proxy (XdpSpeechProvider *self)
{
  g_auto (GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("aa{sv}"));
  GVariant *voices = speech_provider_proxy_get_voices (self->proxy);
  g_autoptr (GVariantIter) voice_iter = NULL;
  GVariant *voice_name = NULL;
  GVariant *voice_id = NULL;
  GVariant *voice_format = NULL;
  GVariant *voice_features = NULL;
  GVariant *voice_languages = NULL;

  if (!voices)
    return g_variant_ref_sink (g_variant_builder_end (&builder));

  voice_iter = g_variant_iter_new (voices);
  while (g_variant_iter_loop (voice_iter, "(@s@s@s@t@as)",
                              &voice_name, &voice_id, &voice_format,
                              &voice_features, &voice_languages))
    {
      GVariantDict dict;

      g_variant_dict_init (&dict, NULL);
      g_variant_dict_insert_value (&dict, "name", voice_name);
      g_variant_dict_insert_value (&dict, "identifier", voice_id);
      g_variant_dict_insert_value (&dict, "output-format", voice_format);
      g_variant_dict_insert_value (&dict, "features", voice_features);
      g_variant_dict_insert_value (&dict, "languages", voice_languages);
      g_variant_dict_insert (&dict, "provider", "s", self->bus_name);
      g_variant_builder_add_value (&builder, g_variant_dict_end (&dict));
    }

  return g_variant_ref_sink (g_variant_builder_end (&builder));
}

static DexFuture *
get_voices (XdpSpeechProvider *self)
{
  g_assert (self->proxy);

  if (self->voices == NULL)
    {
      g_autoptr (GError) error = NULL;

      if (!dex_await (ensure_active (self), &error))
        return dex_future_new_for_error (g_steal_pointer (&error));
    }

  /* Another caller might have filled the cache while we were waiting */
  if (self->voices == NULL)
    self->voices = voices_from_proxy (self);

  return dex_future_new_take_variant (g_variant_ref (self->voices));
}

DexFuture *
xdp_speech_provider_get_name (XdpSpeechProvider *self)
{
  g_assert (self->proxy);

  if (self->name == NULL)
    {
      g_autoptr (GError) error = NULL;

      if (!dex_await (ensure_active (self), &error))
        return dex_future_new_for_error (g_steal_pointer (&error));
    }

  /* Another caller might have filled the cache while we were waiting */
  if (self->name == NULL)
    {
      const char *name = NULL;

      name = speech_provider_proxy_get_name (self->proxy);

      if (!name)
        return dex_future_new_for_error (
            g_error_new (G_IO_ERROR, G_IO_ERROR_FAILED, "Provider has no name"));

      self->name = g_variant_ref_sink (g_variant_new_string (name));
    }

  return dex_future_new_take_variant (g_variant_ref (self->name));
}

DexFuture *
xdp_speech_provider_synthesize (XdpSpeechProvider *self,
                                int                pipe_fd,
                                const char        *text,
                                const char        *voice_id,
                                double             pitch,
                                double             rate,
                                gboolean           is_ssml,
                                const char        *language)
{
  g_autoptr (GUnixFDList) fd_list = NULL;
  g_autoptr (GError) error = NULL;
  int fd_id;

  g_assert (self->proxy);

  if (!dex_await (ensure_active (self), &error))
    return dex_future_new_for_error (g_steal_pointer (&error));

  /* Only hand the pipe to the provider, not every fd the app sent */
  fd_list = g_unix_fd_list_new ();
  fd_id = g_unix_fd_list_append (fd_list, pipe_fd, &error);
  if (fd_id < 0)
    return dex_future_new_for_error (g_steal_pointer (&error));

  return speech_provider_proxy_call_synthesize_future (self->proxy,
                                                       g_variant_new_handle (fd_id),
                                                       text, voice_id,
                                                       pitch, rate, is_ssml,
                                                       language,
                                                       G_DBUS_CALL_FLAGS_NONE,
                                                       -1, fd_list);
}

static gboolean
has_name_owner (GDBusProxy *proxy)
{
  g_autofree char *name_owner = g_dbus_proxy_get_name_owner (proxy);

  return name_owner != NULL;
}

static void
on_voices_notify (SpeechProviderProxy *proxy,
                  GParamSpec          *pspec,
                  XdpSpeechProvider   *self)
{
  g_autoptr (GVariant) voices = NULL;

  /* The proxy invalidates its cached properties when the provider exits.
   * The voices did not change, so keep serving the cached ones. */
  if (!has_name_owner (G_DBUS_PROXY (proxy)))
    return;

  /* Nobody has seen the voices yet, so they will be fetched when needed */
  if (!self->voices)
    return;

  /* The provider changed its voices, or started again with different ones.
   * Merely starting again with the same voices is not a change. */
  voices = voices_from_proxy (self);
  if (g_variant_equal (voices, self->voices))
    return;

  g_clear_pointer (&self->voices, g_variant_unref);
  self->voices = g_steal_pointer (&voices);
  g_signal_emit (self, provider_signals[VOICES_CHANGED], 0);
}

static void
on_name_notify (SpeechProviderProxy *proxy,
                GParamSpec          *pspec,
                XdpSpeechProvider   *self)
{
  if (has_name_owner (G_DBUS_PROXY (proxy)))
    g_clear_pointer (&self->name, g_variant_unref);
}

static DexFuture *
init_provider_fiber (gpointer user_data)
{
  XdpSpeechProvider *self = XDP_SPEECH_PROVIDER (user_data);
  g_autoptr (GError) error = NULL;

  self->proxy = dex_await_object (
      speech_provider_proxy_proxy_new_future (self->connection,
                                              G_DBUS_PROXY_FLAGS_DO_NOT_AUTO_START_AT_CONSTRUCTION |
                                              G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES,
                                              self->bus_name,
                                              self->obj_path),
      &error);
  if (error)
    return dex_future_new_for_error (g_steal_pointer (&error));

  /* Voices and Name are read from the proxy's property cache. With
   * G_DBUS_PROXY_FLAGS_GET_INVALIDATED_PROPERTIES, the proxy fetches
   * invalidated properties before notifying, so the cache is never empty
   * when we get notified. */
  g_signal_connect_object (self->proxy, "notify::voices",
                           G_CALLBACK (on_voices_notify), self, 0);
  g_signal_connect_object (self->proxy, "notify::name",
                           G_CALLBACK (on_name_notify), self, 0);

  return dex_future_new_true ();
}

static void
on_name_owner_notify (GDBusProxy *proxy,
                      GParamSpec *pspec,
                      DexPromise *promise)
{
  if (has_name_owner (proxy))
    {
      dex_promise_resolve_boolean (promise, TRUE);
    }
}

static void
unref_dex_in_closure (DexPromise *promise,
                      GClosure   *closure)
{
  dex_unref (promise);
}

typedef struct
{
  GDBusProxy *proxy;
  gulong handler_id;
} NameOwnerWait;

static void
name_owner_wait_free (NameOwnerWait *wait)
{
  g_clear_signal_handler (&wait->handler_id, wait->proxy);
  g_clear_object (&wait->proxy);
  g_free (wait);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC (NameOwnerWait, name_owner_wait_free)

static DexFuture *
disconnect_on_name_owner_notify (DexFuture     *future,
                                 NameOwnerWait *wait)
{
  g_clear_signal_handler (&wait->handler_id, wait->proxy);

  return dex_ref (future);
}

static DexFuture *
wait_for_name_owner (XdpSpeechProvider *self)
{
  g_autoptr (NameOwnerWait) wait = NULL;
  DexPromise *name_owner_promise = NULL;
  DexFuture *future = NULL;

  if (has_name_owner (G_DBUS_PROXY (self->proxy)))
    return dex_future_new_for_boolean (TRUE);

  name_owner_promise = dex_promise_new ();

  wait = g_new0 (NameOwnerWait, 1);
  wait->proxy = g_object_ref (G_DBUS_PROXY (self->proxy));
  wait->handler_id = g_signal_connect_data (self->proxy, "notify::g-name-owner",
                                            G_CALLBACK (on_name_owner_notify),
                                            dex_ref (name_owner_promise),
                                            (GClosureNotify) unref_dex_in_closure,
                                            0);

  future = dex_future_with_timeout_msec (DEX_FUTURE (name_owner_promise), PROVIDER_INIT_MAX_MSEC);

  future = dex_future_finally (future, (DexFutureCallback) disconnect_on_name_owner_notify,
                               g_steal_pointer (&wait), (GDestroyNotify) name_owner_wait_free);

  return future;
}

static DexFuture *
ensure_active (XdpSpeechProvider *self)
{
  DexFuture *start;

  if (!self->proxy)
    return dex_future_new_for_boolean (FALSE);

  if (has_name_owner (G_DBUS_PROXY (self->proxy)))
    return dex_future_new_for_boolean (TRUE);

  start = dex_dbus_connection_call (self->connection,
                                    "org.freedesktop.DBus",
                                    "/org/freedesktop/DBus",
                                    "org.freedesktop.DBus",
                                    "StartServiceByName",
                                    g_variant_new ("(su)", self->bus_name, 0),
                                    NULL,
                                    G_DBUS_CALL_FLAGS_NONE,
                                    -1);

  /* Fail as soon as either fails, e.g. when the provider cannot be started */
  return dex_future_all_race (start, wait_for_name_owner (self), NULL);
}

static DexFuture *
xdp_speech_provider_init_proxy (XdpSpeechProvider *self)
{
  return dex_future_first (
      dex_scheduler_spawn (NULL, 0, init_provider_fiber, g_object_ref (self), g_object_unref),
      dex_cancellable_new_from_cancellable (self->cancellable), NULL);
}

static XdpSpeechProvider *
xdp_speech_provider_new (const char      *bus_name,
                         const char      *obj_path,
                         GDBusConnection *connection)
{
  XdpSpeechProvider *self = g_object_new (XDP_TYPE_SPEECH_PROVIDER, NULL);

  self->bus_name = g_strdup (bus_name);
  self->obj_path = g_strdup (obj_path);
  self->connection = connection;
  self->cancellable = g_cancellable_new ();

  return self;
}

static void
xdp_speech_provider_init (XdpSpeechProvider *self)
{
}

static void
xdp_speech_provider_dispose (GObject *object)
{
  XdpSpeechProvider *self = XDP_SPEECH_PROVIDER (object);

  g_cancellable_cancel (self->cancellable);
  g_clear_object (&self->cancellable);
  g_clear_pointer (&self->voices, g_variant_unref);
  g_clear_pointer (&self->name, g_variant_unref);
  g_clear_object (&self->proxy);
  g_clear_pointer (&self->bus_name, g_free);
  g_clear_pointer (&self->obj_path, g_free);

  G_OBJECT_CLASS (xdp_speech_provider_parent_class)->dispose (object);
}

static void
xdp_speech_provider_class_init (XdpSpeechProviderClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_speech_provider_dispose;

  provider_signals[VOICES_CHANGED] =
      g_signal_new ("voices-changed",
                    G_TYPE_FROM_CLASS (klass),
                    G_SIGNAL_RUN_LAST,
                    0, NULL, NULL, NULL,
                    G_TYPE_NONE, 0);
}

/* XdpSpeechProviderStore */

typedef struct _XdpSpeechProviderStore
{
  GObject parent;

  GDBusConnection *connection;       /* (unowned) */
  GAppInfoMonitor *app_info_monitor; /* (owned) */
  GHashTable      *providers;        /* (owned) char * -> XdpSpeechProvider */
  DexFuture       *batch;            /* (owned) (nullable) */
} XdpSpeechProviderStore;

G_DEFINE_FINAL_TYPE (XdpSpeechProviderStore,
                     xdp_speech_provider_store,
                     G_TYPE_OBJECT)

enum
{
  STORE_CHANGED,
  N_STORE_SIGNALS,
};

static unsigned int store_signals[N_STORE_SIGNALS] = { 0 };

static void
on_provider_voices_changed (XdpSpeechProvider      *provider,
                            XdpSpeechProviderStore *store)
{
  g_signal_emit (store, store_signals[STORE_CHANGED], 0);
}

static DexFuture *
on_batch_complete (DexFuture *completed,
                   gpointer   user_data)
{
  XdpSpeechProviderStore *store = XDP_SPEECH_PROVIDER_STORE (user_data);

  g_signal_emit (store, store_signals[STORE_CHANGED], 0);

  return NULL;
}

static void
xdp_speech_provider_store_collect (XdpSpeechProviderStore *store)
{
  g_autolist (GDesktopAppInfo) implementations = NULL;
  g_autoptr (GHashTable) new_names = NULL;
  g_autoptr (GPtrArray) futures = NULL;
  GHashTableIter iter;
  gboolean removed = FALSE;
  char *bus_name;
  char *obj_path;

  new_names = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_free);
  implementations = g_desktop_app_info_get_implementations (PROVIDER_INTERFACE);

  for (GList *l = implementations; l; l = l->next)
    {
      GDesktopAppInfo *app_info = G_DESKTOP_APP_INFO (l->data);
      const char *app_id = g_app_info_get_id (G_APP_INFO (app_info));
      g_autofree char *name = NULL;
      g_autofree char *path = NULL;

      if (!app_id || !g_str_has_suffix (app_id, ".desktop"))
        continue;

      name = g_strndup (app_id, strlen (app_id) - strlen (".desktop"));

      if (g_hash_table_contains (new_names, name))
        continue;

      path = xdp_app_id_to_object_path (name);
      if (!path)
        {
          g_warning ("Ignoring speech provider with invalid application ID %s", name);
          continue;
        }

      g_hash_table_insert (new_names,
                           g_steal_pointer (&name),
                           g_steal_pointer (&path));
    }

  g_hash_table_iter_init (&iter, store->providers);
  while (g_hash_table_iter_next (&iter, (gpointer *) &bus_name, NULL))
    {
      if (!g_hash_table_contains (new_names, bus_name))
        {
          g_hash_table_iter_remove (&iter);
          removed = TRUE;
        }
    }

  if (removed)
    g_signal_emit (store, store_signals[STORE_CHANGED], 0);

  futures = g_ptr_array_new_with_free_func (dex_unref);

  g_hash_table_iter_init (&iter, new_names);
  while (g_hash_table_iter_next (&iter, (gpointer *) &bus_name, (gpointer *) &obj_path))
    {
      XdpSpeechProvider *provider;

      if (g_hash_table_contains (store->providers, bus_name))
        continue;

      provider = xdp_speech_provider_new (bus_name, obj_path,
                                          store->connection);
      g_signal_connect_object (provider, "voices-changed",
                               G_CALLBACK (on_provider_voices_changed),
                               store, 0);
      g_hash_table_insert (store->providers, g_strdup (bus_name), provider);
      g_ptr_array_add (futures,
                       xdp_speech_provider_init_proxy (provider));
    }

  if (futures->len > 0)
    {
      DexFuture *batch;

      batch = dex_future_finally (
          dex_future_allv ((DexFuture **) futures->pdata, futures->len),
          on_batch_complete,
          store, NULL);

      if (store->batch)
        store->batch = dex_future_all (store->batch, batch, NULL);
      else
        store->batch = batch;
    }
}

static void
on_app_info_changed (GAppInfoMonitor       *monitor,
                     XdpSpeechProviderStore *store)
{
  xdp_speech_provider_store_collect (store);
}

static void
xdp_speech_provider_store_init (XdpSpeechProviderStore *store)
{
}

static void
xdp_speech_provider_store_dispose (GObject *object)
{
  XdpSpeechProviderStore *store = XDP_SPEECH_PROVIDER_STORE (object);

  dex_clear (&store->batch);
  g_clear_pointer (&store->providers, g_hash_table_unref);
  g_clear_object (&store->app_info_monitor);

  G_OBJECT_CLASS (xdp_speech_provider_store_parent_class)->dispose (object);
}

static void
xdp_speech_provider_store_class_init (XdpSpeechProviderStoreClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = xdp_speech_provider_store_dispose;

  store_signals[STORE_CHANGED] =
      g_signal_new ("changed",
                    G_TYPE_FROM_CLASS (klass),
                    G_SIGNAL_RUN_LAST,
                    0, NULL, NULL, NULL,
                    G_TYPE_NONE, 0);
}

XdpSpeechProviderStore *
xdp_speech_provider_store_new (GDBusConnection *connection)
{
  g_autoptr (XdpSpeechProviderStore) store = NULL;

  store = g_object_new (XDP_TYPE_SPEECH_PROVIDER_STORE, NULL);
  store->connection = connection;
  store->providers =
      g_hash_table_new_full (g_str_hash, g_str_equal, g_free, g_object_unref);

  store->app_info_monitor = g_app_info_monitor_get ();
  g_signal_connect_object (store->app_info_monitor, "changed",
                           G_CALLBACK (on_app_info_changed), store, 0);

  xdp_speech_provider_store_collect (store);

  return g_steal_pointer (&store);
}

DexFuture *
xdp_speech_provider_store_wait_ready (XdpSpeechProviderStore *store)
{
  return store->batch ? dex_ref (store->batch) : dex_future_new_for_boolean (TRUE);
}

XdpSpeechProvider *
xdp_speech_provider_store_lookup (XdpSpeechProviderStore *store,
                                  const char             *provider_id)
{
  XdpSpeechProvider *provider = g_hash_table_lookup (store->providers, provider_id);

  if (!provider || !provider->proxy)
    return NULL;

  return g_object_ref (provider);
}

DexFuture *
xdp_speech_provider_store_get_voices (XdpSpeechProviderStore *store)
{
  g_auto (GVariantBuilder) builder = G_VARIANT_BUILDER_INIT (G_VARIANT_TYPE ("aa{sv}"));
  g_autoptr (GPtrArray) providers = g_hash_table_get_values_as_ptr_array (store->providers);

  /* Hold strong references to the current providers because the
   * providers hash table might change during awaits. */
  g_ptr_array_set_free_func (providers, g_object_unref);
  for (size_t i = 0; i < providers->len; i++)
    g_object_ref (G_OBJECT (providers->pdata[i]));

  for (size_t i = 0; i < providers->len; i++)
    {
      XdpSpeechProvider *provider = XDP_SPEECH_PROVIDER (providers->pdata[i]);
      g_autoptr (GVariantIter) voice_iter = NULL;
      GVariant *voice_dict = NULL;
      g_autoptr (GError) error = NULL;
      g_autoptr (GVariant) provider_voices = NULL;

      if (!provider->proxy)
        continue;

      provider_voices = dex_await_variant (get_voices (provider), &error);
      if (error)
        {
          g_warning ("Error getting voices from provider: %s", error->message);
          continue;
        }

      voice_iter = g_variant_iter_new (provider_voices);
      while (g_variant_iter_loop (voice_iter, "@a{sv}", &voice_dict))
        g_variant_builder_add_value (&builder, voice_dict);
    }

  return dex_future_new_take_variant (g_variant_builder_end (&builder));
}
