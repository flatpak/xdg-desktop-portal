/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */
#include "config.h"
#include "model-stream.h"
#include "xdp-utils.h"

typedef struct {
  ModelRequest *request;
  const char *method;
  const char *handle;
  const char *session;
  int64_t rate;
  int64_t channels;
  unsigned clip_count;
  unsigned next_clip;
} Stream;

static gboolean
invalid (GError **error, const char *reason)
{
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, reason);
  return FALSE;
}

static void
emit_text (Stream *stream, const char *signal, const char *text, gboolean done)
{
  model_request_emit_signal (stream->request, signal,
                             g_variant_new ("(oosb)", stream->handle, stream->session, text, done));
}

static const char *
string_member (JsonObject *object, const char *key, const char *fallback)
{
  JsonNode *node = json_object_get_member (object, key);
  if (!node || JSON_NODE_HOLDS_NULL (node))
    return fallback;
  return json_node_get_value_type (node) == G_TYPE_STRING ? json_node_get_string (node) : NULL;
}

static gboolean
invalid_audio (GError **error, const char *reason)
{
  g_autofree char *message = g_strconcat ("aileron.Inference.GenerationFailed: ", reason, NULL);
  g_dbus_error_set_dbus_error (error, "org.freedesktop.DBus.Error.Failed", message, NULL);
  return FALSE;
}

static gboolean
audio_reply (Stream *s, JsonObject *chunk, gboolean final, GError **error)
{
  const char *encoded = string_member (chunk, "audio_base64", NULL);
  const char *format = string_member (chunk, "sample_format", NULL);
  JsonNode *rate_node = json_object_get_member (chunk, "sample_rate");
  JsonNode *channels_node = json_object_get_member (chunk, "channels");
  if (!rate_node || json_node_get_value_type (rate_node) != G_TYPE_INT64 ||
      !channels_node || json_node_get_value_type (channels_node) != G_TYPE_INT64)
    return invalid_audio (error, "Expected integer sample rate and channel count");
  int64_t rate = json_node_get_int (rate_node);
  int64_t channels = json_node_get_int (channels_node);
  if (!encoded || strlen (encoded) > 349528 || g_strcmp0 (format, "s16le") != 0 ||
      rate < 8000 || rate > 192000 || channels < 1 || channels > 2 ||
      (s->rate && (rate != s->rate || channels != s->channels)))
    return invalid_audio (error, "Invalid synthesized audio metadata");
  size_t length;
  g_autofree uint8_t *pcm = g_base64_decode (encoded, &length);
  g_autofree char *canonical = g_base64_encode (pcm, length);
  if (!g_str_equal (encoded, canonical) || length > 262144 || length % (channels * 2) ||
      final != (length == 0) || (final && !s->rate))
    return invalid_audio (error, "Invalid synthesized audio frame");
  s->rate = rate;
  s->channels = channels;
  model_request_emit_signal (s->request, "AudioReceived",
    g_variant_new ("(oo@ayuusb)", s->handle, s->session,
                   g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE, pcm, length, 1),
                   (uint32_t) rate, (uint32_t) channels, format, final));
  return TRUE;
}

static gboolean
on_reply (JsonObject *reply, gboolean final, gpointer data, GError **error)
{
  Stream *s = data;
  if (g_str_equal (s->method, "StreamSynthesize"))
    {
      JsonNode *chunk = json_object_get_member (reply, "chunk");
      return chunk && JSON_NODE_HOLDS_OBJECT (chunk)
               ? audio_reply (s, json_node_get_object (chunk), final, error)
               : invalid_audio (error, "Missing audio chunk");
    }
  if (g_str_equal (s->method, "StreamTranscribeClips"))
    {
      JsonNode *index;
      const char *text;
      JsonNode *done;
      gboolean clip_done;

      index = json_object_get_member (reply, "clip_index");
      text = string_member (reply, "token", NULL);
      done = json_object_get_member (reply, "clip_done");
      if (!index || json_node_get_value_type (index) != G_TYPE_INT64 ||
          json_node_get_int (index) != s->next_clip || !text || !done ||
          json_node_get_value_type (done) != G_TYPE_BOOLEAN)
        return invalid (error, "Invalid clip transcription event");
      clip_done = json_node_get_boolean (done);
      if (final != (clip_done && s->next_clip + 1 == s->clip_count))
        return invalid (error, "Unexpected end of clip transcription");
      model_request_emit_signal (s->request, "ClipTranscriptionReceived",
                                 g_variant_new ("(oousb)", s->handle, s->session, s->next_clip, text, clip_done));
      if (clip_done)
        s->next_clip++;
      return TRUE;
    }
  if (g_str_equal (s->method, "StreamTranscribe"))
    {
      const char *token = json_object_get_string_member_with_default (reply, "token", NULL);
      if (!token)
        return invalid (error, "Missing text token");
      emit_text (s, "TranscriptionReceived", token, final);
      return TRUE;
    }
  return invalid (error, "Unknown model stream method");
}

static gboolean
forward_reply (JsonObject *reply, gboolean final, gpointer data, GError **error)
{
  Stream *stream = data;
  if (g_str_equal (stream->method, "Prewarm"))
    return TRUE;
  if (!on_reply (reply, final, stream, error))
    return FALSE;
  /* Don't let a fast producer fill the D-Bus output queue. */
  return model_request_flush (stream->request, error);
}

void
model_report_clip_error (GError **error, unsigned int count)
{
  g_autoptr(GError) cause = NULL;
  g_autofree char *name = NULL;
  const char *message = "Transcription failed";
  XdgDesktopPortalErrorEnum code = XDG_DESKTOP_PORTAL_ERROR_FAILED;

  cause = g_steal_pointer (error);
  name = g_dbus_error_get_remote_error (cause);
  g_debug ("Batch transcription failed: %s", cause->message);
  if (g_error_matches (cause, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
      g_strcmp0 (name, "aileron.Inference.RequestCancelled") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_CANCELLED;
      message = "Transcription cancelled";
    }
  else if (g_strcmp0 (name, "aileron.Inference.UnsupportedLanguage") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_UNSUPPORTED_LANGUAGE;
      message = "Unsupported language";
    }
  else if (g_strcmp0 (name, "aileron.Inference.InvalidInput") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_INVALID_ARGUMENT;
      message = "Invalid transcription input";
    }
  else if (g_strcmp0 (name, "aileron.Inference.SafetyRefusal") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_SAFETY_REFUSAL;
      message = "Transcription refused";
    }
  else if (g_strcmp0 (name, "aileron.Inference.ContextWindowExceeded") == 0)
    {
      code = XDG_DESKTOP_PORTAL_ERROR_CONTEXT_WINDOW_EXCEEDED;
      message = "Input exceeds the context window";
    }
  g_dbus_error_strip_remote_error (cause);
  if (g_str_has_prefix (cause->message, "clip ") &&
      cause->message[5] >= '0' && cause->message[5] < '0' + (int) count &&
      cause->message[6] == ':')
    g_set_error (error, XDG_DESKTOP_PORTAL_ERROR, code, "clip %c: %s", cause->message[5], message);
  else
    g_set_error_literal (error, XDG_DESKTOP_PORTAL_ERROR, code, message);
}

gboolean
model_stream_call (ModelRequest *request, const char *method, JsonObject *args, gboolean streaming,
                   gboolean retain_until_reply, DexFuture *closed, GError **error)
{
  g_autofree char *name = g_strconcat ("aileron.Inference.", method, NULL);
  Stream stream = { .request = request, .method = method,
                    .handle = model_request_get_handle (request),
                    .session = model_request_get_session_handle (request) };
  if (g_str_equal (method, "StreamTranscribeClips"))
    stream.clip_count = json_array_get_length (json_object_get_array_member (args, "media_paths"));
  return model_varlink_call (name, args, streaming, retain_until_reply,
                             closed, forward_reply, &stream, error);
}
