/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */
#include "config.h"

#include "model-varlink.h"

#include <unistd.h>

#include <gio/gunixsocketaddress.h>

static DexFuture *
interruptible (DexFuture *operation,
               DexFuture *cancelled)
{
  if (cancelled == NULL)
    return operation;
  return dex_future_first (dex_ref (cancelled), operation, NULL);
}

static GSocketConnection *
connect_daemon (DexFuture *cancelled,
                GError   **error)
{
  const char *dir = g_getenv ("AILERON_RUNTIME_DIR");
  g_autofree char *fallback = NULL;
  g_autofree char *path = NULL;
  g_autoptr(GSocketAddress) address = NULL;
  g_autoptr(GSocketClient) client = g_socket_client_new ();

  if (!dir)
    dir = g_getenv ("XDG_RUNTIME_DIR");
  if (!dir)
    dir = fallback = g_strdup_printf ("/run/user/%u", getuid ());
  path = g_strconcat (dir, "/aileron.socket", NULL);
  address = g_unix_socket_address_new (path);
  return dex_await_object (interruptible (
    dex_socket_client_connect (client, G_SOCKET_CONNECTABLE (address)), cancelled), error);
}

static gboolean
send_request (GOutputStream *out,
              const char    *method,
              JsonObject    *parameters,
              gboolean       stream,
              DexFuture     *cancelled,
              DexFuture     *terminator_interrupt,
              GError       **error)
{
  g_autoptr(JsonNode) root = json_node_init_object (json_node_alloc (), NULL);
  JsonObject *object = json_object_new ();
  g_autofree char *wire = NULL;
  size_t length;

  json_node_take_object (root, object);
  json_object_set_string_member (object, "method", method);
  json_object_set_object_member (object, "parameters", json_object_ref (parameters));
  if (stream)
    json_object_set_boolean_member (object, "more", TRUE);
  wire = json_to_string (root, FALSE);
  /* The daemon cannot dispatch an unterminated frame. Keep the body
   * interruptible even when publishing media requires draining the reply. */
  length = strlen (wire);
  g_autoptr(GBytes) message = g_bytes_new_take (g_steal_pointer (&wire), length);
  for (size_t pos = 0; pos < length;)
    {
      g_autoptr(GBytes) rest = g_bytes_new_from_bytes (message, pos, length - pos);
      int64_t written = dex_await_int64 (interruptible (
        dex_output_stream_write_bytes (out, rest, G_PRIORITY_DEFAULT), cancelled), error);
      if (*error)
        return FALSE;
      if (written <= 0)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Daemon socket closed");
          return FALSE;
        }
      pos += written;
    }
  if (cancelled && !dex_future_is_pending (cancelled))
    {
      dex_future_get_value (cancelled, error);
      return FALSE;
    }
  g_autoptr(GBytes) terminator = g_bytes_new_static ("", 1);
  int64_t written = dex_await_int64 (interruptible (
    dex_output_stream_write_bytes (out, terminator, G_PRIORITY_DEFAULT), terminator_interrupt), error);
  if (!*error && written != 1)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_CLOSED, "Daemon socket closed");
  return written == 1;
}

static gboolean
decode_reply (GString       *frame,
              gboolean       stream,
              ModelReplyFunc reply,
              gpointer       data,
              gboolean      *final,
              GError       **error)
{
  g_autoptr(JsonParser) parser = json_parser_new ();
  JsonNode *root, *parameters, *name, *continues;
  JsonObject *object;
  g_autoptr(JsonObject) empty = NULL;

  if (!json_parser_load_from_data (parser, frame->str, frame->len, error))
    return FALSE;
  root = json_parser_get_root (parser);
  if (!JSON_NODE_HOLDS_OBJECT (root))
    goto invalid;
  object = json_node_get_object (root);
  name = json_object_get_member (object, "error");
  if (name)
    {
      if (json_node_get_value_type (name) != G_TYPE_STRING ||
          !g_dbus_is_interface_name (json_node_get_string (name)))
        goto invalid;
      const char *error_name = json_node_get_string (name);
      const char *reason = NULL;
      parameters = json_object_get_member (object, "parameters");
      if (parameters && JSON_NODE_HOLDS_OBJECT (parameters))
        reason = json_object_get_string_member_with_default (
          json_node_get_object (parameters),
          g_str_equal (error_name, "aileron.Inference.PermissionPromptRequired") ? "capability" : "reason",
          NULL);
      g_dbus_error_set_dbus_error (error, error_name, reason ? reason : error_name, NULL);
      return FALSE;
    }
  continues = json_object_get_member (object, "continues");
  if (continues && json_node_get_value_type (continues) != G_TYPE_BOOLEAN)
    goto invalid;
  *final = !continues || !json_node_get_boolean (continues);
  parameters = json_object_get_member (object, "parameters");
  if ((!stream && !*final) || (parameters && !JSON_NODE_HOLDS_OBJECT (parameters)))
    goto invalid;
  if (!parameters)
    empty = json_object_new ();
  return reply (parameters ? json_node_get_object (parameters) : empty, *final, data, error);

invalid:
  g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid Varlink reply");
  return FALSE;
}

gboolean
model_varlink_call (const char     *method,
                    JsonObject     *parameters,
                    gboolean        stream,
                    gboolean        retain_until_reply,
                    DexFuture      *cancelled,
                    ModelReplyFunc  reply,
                    gpointer        data,
                    GError        **error)
{
  g_autoptr(GSocketConnection) conn = connect_daemon (cancelled, error);
  g_autoptr(GString) frame = g_string_new (NULL);
  gboolean final = FALSE;
  /* A published /proc/self/fd number must not be recycled before the daemon
   * opens it. The first inference reply acknowledges consumption. Request.Close
   * still sends CancelRequest independently while this fiber waits.
   * Prewarm has no request number and retains its slot until the daemon replies. */
  DexFuture *interrupt = retain_until_reply ? NULL : cancelled;

  if (!conn || !send_request (g_io_stream_get_output_stream (G_IO_STREAM (conn)),
                              method, parameters, stream, cancelled, interrupt, error))
    return FALSE;
  while (!final)
    {
      GInputStream *in = g_io_stream_get_input_stream (G_IO_STREAM (conn));
      g_autoptr(GBytes) bytes = dex_await_boxed (interruptible (
        dex_input_stream_read_bytes (in, 16384, G_PRIORITY_DEFAULT), interrupt), error);
      size_t left;
      const char *p;

      if (!bytes)
        return FALSE;
      p = g_bytes_get_data (bytes, &left);
      if (!left)
        {
          g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT,
                               "Daemon closed before its final reply");
          return FALSE;
        }
      while (left)
        {
          const char *end = memchr (p, 0, left);
          size_t count = end ? (size_t) (end - p) : left;
          if (frame->len + count > 64 * 1024 * 1024)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                   "Varlink frame too large");
              return FALSE;
            }
          g_string_append_len (frame, p, count);
          if (!end)
            break;
          if (!decode_reply (frame, stream, reply, data, &final, error))
            return FALSE;
          interrupt = cancelled;
          g_string_truncate (frame, 0);
          p = end + 1;
          left -= count + 1;
          if (final && left)
            {
              g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                   "Data after final Varlink reply");
              return FALSE;
            }
        }
    }
  return TRUE;
}

static gboolean
save_reply (JsonObject *parameters, gboolean final, gpointer data, GError **error)
{
  JsonObject **result = data;
  *result = json_object_ref (parameters);
  return TRUE;
}

JsonObject *
model_varlink_unary (const char *method, JsonObject *parameters, DexFuture *cancelled, GError **error)
{
  g_autoptr(JsonObject) result = NULL;
  if (!model_varlink_call (method, parameters, FALSE, FALSE, cancelled, save_reply, &result, error))
    return NULL;
  return g_steal_pointer (&result);
}
