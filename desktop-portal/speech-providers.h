/* SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: Copyright © the xdg-desktop-portal contributors
 */

#pragma once

#include <gio/gunixfdlist.h>
#include <libdex.h>

#define XDP_TYPE_SPEECH_PROVIDER (xdp_speech_provider_get_type ())
G_DECLARE_FINAL_TYPE (XdpSpeechProvider,
                      xdp_speech_provider,
                      XDP, SPEECH_PROVIDER,
                      GObject)

const char * xdp_speech_provider_get_bus_name (XdpSpeechProvider *self);

const char * xdp_speech_provider_get_name (XdpSpeechProvider *self);

GVariant * xdp_speech_provider_get_voices (XdpSpeechProvider *self);

gboolean xdp_speech_provider_is_ready (XdpSpeechProvider *self);

DexFuture * xdp_speech_provider_ensure_active (XdpSpeechProvider *self);

DexFuture * xdp_speech_provider_synthesize (XdpSpeechProvider *self,
                                            GVariant          *pipe_fd,
                                            const char        *text,
                                            const char        *voice_id,
                                            double             pitch,
                                            double             rate,
                                            gboolean           is_ssml,
                                            const char        *language,
                                            GUnixFDList       *fd_list);

#define XDP_TYPE_SPEECH_PROVIDER_STORE (xdp_speech_provider_store_get_type ())
G_DECLARE_FINAL_TYPE (XdpSpeechProviderStore,
                      xdp_speech_provider_store,
                      XDP, SPEECH_PROVIDER_STORE,
                      GObject)

XdpSpeechProviderStore * xdp_speech_provider_store_new (GDBusConnection *connection);

DexFuture * xdp_speech_provider_store_wait_ready (XdpSpeechProviderStore *store);

XdpSpeechProvider * xdp_speech_provider_store_lookup (XdpSpeechProviderStore *store,
                                                      const char             *provider_id);

GList * xdp_speech_provider_store_get_providers (XdpSpeechProviderStore *store);
