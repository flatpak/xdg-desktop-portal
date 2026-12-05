/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#include "config.h"

#include "spoken-language.h"

#include <errno.h>
#include <stdint.h>
#include <sys/stat.h>

#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include "model-session.h"
#include "model-stream.h"
#include "xdp-app-info.h"
#include "xdp-context.h"
#include "xdp-dbus-experimental.h"
#include "xdp-utils.h"

typedef struct _SpokenLanguage SpokenLanguage;
typedef struct _SpokenLanguageClass SpokenLanguageClass;

struct _SpokenLanguage
{
  XdpDbusSpokenLanguage1Skeleton parent_instance;

  XdpContext *context;
  XdpSessionDexStore *sessions;
};

struct _SpokenLanguageClass
{
  XdpDbusSpokenLanguage1SkeletonClass parent_class;
};

GType spoken_language_get_type (void);

static void spoken_language_iface_init (XdpDbusSpokenLanguage1Iface *iface);

G_DEFINE_TYPE_WITH_CODE (SpokenLanguage, spoken_language, XDP_DBUS_TYPE_SPOKEN_LANGUAGE1_SKELETON,
                         G_IMPLEMENT_INTERFACE (XDP_DBUS_TYPE_SPOKEN_LANGUAGE1,
                                                spoken_language_iface_init))

G_DEFINE_AUTOPTR_CLEANUP_FUNC (SpokenLanguage, g_object_unref)

static const char * const spoken_language_use_cases[] = {
  "speech.transcribe",
  "speech.translate",
  "speech.synthesize",
  NULL,
};

static const char * const spoken_language_transcribe_use_cases[] = {
  "speech.transcribe",
  "speech.translate",
  NULL,
};

static const char * const spoken_language_synthesize_use_cases[] = {
  "speech.synthesize",
  NULL,
};

static gboolean
handle_spoken_language_get_use_case_availability (XdpDbusSpokenLanguage1 *object,
                                                  GDBusMethodInvocation  *invocation,
                                                  const char             *arg_use_case,
                                                  GVariant               *arg_options)
{
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(GVariant) availability = NULL;
  g_autoptr(GError) error = NULL;

  if (!model_availability_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (!model_use_case_is_supported (arg_use_case, spoken_language_use_cases))
    {
      availability = model_unsupported_use_case_availability (arg_use_case);

      xdp_dbus_spoken_language1_complete_get_use_case_availability (
        object,
        invocation,
        availability);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  availability = model_get_use_case_availability (
    xdp_app_info_get_id (app_info),
    arg_use_case,
    &error);
  if (availability == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_spoken_language1_complete_get_use_case_availability (
    object,
    invocation,
    availability);
  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_spoken_language_create_session (XdpDbusSpokenLanguage1 *object,
                                       GDBusMethodInvocation  *invocation,
                                       const char             *arg_parent_window,
                                       const char             *arg_use_case,
                                       const char             *arg_instructions,
                                       GVariant               *arg_options)
{
  SpokenLanguage *spoken_language = (SpokenLanguage *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;
  XdpSessionDex *session_dex;

  if (!model_validate_use_case_for_session (invocation,
                                            arg_use_case,
                                            spoken_language_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session = model_session_create (spoken_language->context,
                                   app_info,
                                   G_DBUS_INTERFACE_SKELETON (spoken_language),
                                  arg_use_case,
                                  arg_options,
                                  &error);
  if (session == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  session_dex = model_session_get_session (session);
  request = model_request_new (spoken_language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (spoken_language),
                               session_dex,
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  xdp_dbus_spoken_language1_complete_create_session (
    object,
    invocation,
    model_request_get_handle (request));

  if (!model_session_open (session, request, arg_parent_window, arg_instructions))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (model_request_emit_session_response (request, session_dex))
    xdp_session_dex_store_take_session (spoken_language->sessions,
                                        g_steal_pointer (&session));

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_spoken_language_prewarm (XdpDbusSpokenLanguage1 *object,
                                GDBusMethodInvocation  *invocation,
                                const char             *arg_session_handle,
                                GVariant               *arg_options)
{
  SpokenLanguage *spoken_language = (SpokenLanguage *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (spoken_language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_prewarm_options_validate (arg_options, &error))
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (spoken_language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (spoken_language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  xdp_dbus_spoken_language1_complete_prewarm (
    object,
    invocation,
    model_request_get_handle (request));
  model_request_run (request, session, "Prewarm", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static gboolean
handle_spoken_language_stream_transcribe (XdpDbusSpokenLanguage1 *object,
                                          GDBusMethodInvocation  *invocation,
                                          GUnixFDList            *fd_list,
                                          const char             *arg_session_handle,
                                          GVariant               *arg_audio_fd,
                                          GVariant               *arg_options)
{
  SpokenLanguage *spoken_language = (SpokenLanguage *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(XdpSealedFd) sealed_audio = NULL;
  g_autoptr(GPtrArray) clips = NULL;
  gboolean batch;
  const char *method;
  g_autoptr(GError) error = NULL;

  batch = g_variant_is_of_type (arg_audio_fd, G_VARIANT_TYPE ("ah"));
  method = batch ? "StreamTranscribeClips" : "StreamTranscribe";
  session = model_session_lookup (spoken_language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      method,
                                       spoken_language_transcribe_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  options = model_speech_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  if (batch)
    {
      size_t count;

      count = g_variant_n_children (arg_audio_fd);
      if (count < 1 || count > 8)
        {
          g_dbus_method_invocation_return_error_literal (invocation, XDG_DESKTOP_PORTAL_ERROR,
                                                         XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                                         "Expected one to eight audio clips");
          return G_DBUS_METHOD_INVOCATION_HANDLED;
        }
      uint64_t remaining = 64 * 1024 * 1024;
      clips = g_ptr_array_new_with_free_func (g_object_unref);
      for (size_t i = 0; i < count; i++)
        {
          g_autoptr(GVariant) handle = NULL;
          g_autoptr(XdpSealedFd) clip = NULL;
          struct stat st;

          handle = g_variant_get_child_value (arg_audio_fd, i);
          clip = model_seal_fd (handle, fd_list, &error);
          if (!clip || fstat (xdp_sealed_fd_get_fd (clip), &st) < 0)
            {
              g_debug ("Could not inspect clip %zu: %s", i, error ? error->message : g_strerror (errno));
              g_dbus_method_invocation_return_error (invocation, XDG_DESKTOP_PORTAL_ERROR,
                                                     XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                                     "clip %zu: expected a readable, sealable descriptor", i);
              return G_DBUS_METHOD_INVOCATION_HANDLED;
            }
          if (st.st_size <= 0 || st.st_size % 4 || (uint64_t) st.st_size > remaining)
            {
              g_dbus_method_invocation_return_error (invocation, XDG_DESKTOP_PORTAL_ERROR,
                                                     XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                                     "clip %zu: expected nonempty f32le samples within the batch size limit", i);
              return G_DBUS_METHOD_INVOCATION_HANDLED;
            }
          remaining -= st.st_size;
          g_ptr_array_add (clips, g_steal_pointer (&clip));
        }
    }
  else
    sealed_audio = model_seal_fd (arg_audio_fd, fd_list, &error);
  if (error)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (spoken_language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (spoken_language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  json_object_set_object_member (args, "options", g_steal_pointer (&options));
  if (batch)
    {
      model_request_set_media_paths (request, args, clips);
      xdp_dbus_spoken_language1_complete_stream_transcribe_clips (
        object, invocation, NULL, model_request_get_handle (request));
    }
  else
    {
      model_request_set_media_path (request, args, "audio_path", sealed_audio);
      xdp_dbus_spoken_language1_complete_stream_transcribe (
        object, invocation, NULL, model_request_get_handle (request));
    }
  model_request_run (request, session, method, args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static const char *
synthesis_input_error (const char *text, JsonObject *options)
{
  if (strlen (text) > 16 * 1024)
    return "aileron.Inference.InvalidInput: synthesis text exceeds 16384 UTF-8 bytes";
  while (*text && g_unichar_isspace (g_utf8_get_char (text)))
    text = g_utf8_next_char (text);
  if (!*text)
    return "aileron.Inference.InvalidInput: synthesis text must not be empty";
  if (strlen (json_object_get_string_member (options, "voice_id")) > 128)
    return "aileron.Inference.InvalidInput: voice ID exceeds 128 UTF-8 bytes";
  if (strlen (json_object_get_string_member (options, "language_hint")) > 64)
    return "aileron.Inference.InvalidInput: language hint exceeds 64 UTF-8 bytes";
  return NULL;
}

static gboolean
handle_spoken_language_stream_synthesize (XdpDbusSpokenLanguage1 *object,
                                          GDBusMethodInvocation  *invocation,
                                          const char             *arg_session_handle,
                                          const char             *arg_text,
                                          GVariant               *arg_options)
{
  SpokenLanguage *spoken_language = (SpokenLanguage *) object;
  XdpAppInfo *app_info = xdp_invocation_get_app_info (invocation);
  g_autoptr(ModelSession) session = NULL;
  g_autoptr(ModelRequest) request = NULL;
  g_autoptr(JsonObject) options = NULL;
  g_autoptr(GError) error = NULL;

  session = model_session_lookup (spoken_language->sessions,
                                  invocation,
                                  arg_session_handle);
  if (session == NULL)
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (!model_session_ensure_use_case (invocation,
                                      session,
                                      "StreamSynthesize",
                                       spoken_language_synthesize_use_cases))
    return G_DBUS_METHOD_INVOCATION_HANDLED;

  if (arg_text[0] == '\0')
    {
      g_dbus_method_invocation_return_error (invocation,
                                             XDG_DESKTOP_PORTAL_ERROR,
                                             XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT,
                                             "Synthesis text must not be empty");
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  options = model_synthesis_options_from_vardict (arg_options, &error);
  if (options == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  request = model_request_new (spoken_language->context,
                               app_info,
                               G_DBUS_INTERFACE_SKELETON (spoken_language),
                               model_session_get_session (session),
                               arg_options,
                               &error);
  if (request == NULL)
    {
      g_dbus_method_invocation_return_gerror (invocation, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }

  g_autoptr(JsonObject) args = json_object_new ();
  xdp_dbus_spoken_language1_complete_stream_synthesize (
    object,
    invocation,
    model_request_get_handle (request));
  const char *invalid = synthesis_input_error (arg_text, options);
  if (invalid)
    {
      error = g_dbus_error_new_for_dbus_error ("org.freedesktop.DBus.Error.Failed", invalid);
      model_request_emit_error (request, error);
      return G_DBUS_METHOD_INVOCATION_HANDLED;
    }
  json_object_set_object_member (args, "options", g_steal_pointer (&options));
  json_object_set_string_member (args, "text", arg_text);
  model_request_run (request, session, "StreamSynthesize", args);

  return G_DBUS_METHOD_INVOCATION_HANDLED;
}

static void
spoken_language_iface_init (XdpDbusSpokenLanguage1Iface *iface)
{
  iface->handle_get_use_case_availability = handle_spoken_language_get_use_case_availability;
  iface->handle_create_session = handle_spoken_language_create_session;
  iface->handle_prewarm = handle_spoken_language_prewarm;
  iface->handle_stream_transcribe = handle_spoken_language_stream_transcribe;
  iface->handle_stream_transcribe_clips = handle_spoken_language_stream_transcribe;
  iface->handle_stream_synthesize = handle_spoken_language_stream_synthesize;
}

static void
spoken_language_dispose (GObject *object)
{
  SpokenLanguage *spoken_language = (SpokenLanguage *) object;

  g_clear_object (&spoken_language->sessions);

  G_OBJECT_CLASS (spoken_language_parent_class)->dispose (object);
}

static void
spoken_language_init (SpokenLanguage *spoken_language)
{
}

static void
spoken_language_class_init (SpokenLanguageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS (klass);

  object_class->dispose = spoken_language_dispose;
}

static SpokenLanguage *
spoken_language_new (XdpContext *context)
{
  SpokenLanguage *spoken_language;

  spoken_language = g_object_new (spoken_language_get_type (), NULL);
  spoken_language->context = context;
  spoken_language->sessions = model_session_store_new ();

  xdp_dbus_spoken_language1_set_version (XDP_DBUS_SPOKEN_LANGUAGE1 (spoken_language), 2);

  return spoken_language;
}

void
init_spoken_language (XdpContext *context)
{
  g_autoptr(SpokenLanguage) spoken_language = NULL;

  if (!xdp_context_is_experimental_portal_enabled (context, "SpokenLanguage1"))
    return;

  spoken_language = spoken_language_new (context);
  xdp_context_take_and_export_portal (
    context,
    G_DBUS_INTERFACE_SKELETON (g_steal_pointer (&spoken_language)),
    XDP_ENTITLEMENT_SPOKEN_LANGUAGE,
    XDP_CONTEXT_EXPORT_FLAGS_RUN_IN_FIBER);
}
