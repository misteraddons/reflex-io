#pragma once

/*
 * JVS host metadata uses zero-based source ids internally.  The bus assigns
 * one-based addresses and supports at most four devices in JVSIO_c.
 * Keep the small source/slot rules here so the donor and input paths cannot
 * drift from the host protocol's ownership model.
 */
#include <stdint.h>

#include "jvsio/JVSIO_c.h"

#define JVS_ROUTING_MAX_DEVICES JVSIO_MAX_DEVICES
#define JVS_ROUTING_INVALID_SOURCE 0xffu

static inline uint8_t jvsRoutingAddressIndex(uint8_t address) {
  return address == 0 || address > JVS_ROUTING_MAX_DEVICES
             ? JVS_ROUTING_INVALID_SOURCE
             : (uint8_t)(address - 1);
}

static inline uint8_t jvsRoutingPlayerOrdinal(uint8_t player,
                                               const uint8_t* player_sources,
                                               uint8_t player_count) {
  if (!player_sources || player >= player_count ||
      player_sources[player] >= JVS_ROUTING_MAX_DEVICES) {
    return JVS_ROUTING_INVALID_SOURCE;
  }

  uint8_t ordinal = 0;
  const uint8_t source = player_sources[player];
  for (uint8_t index = 0; index < player; ++index) {
    if (player_sources[index] == source) {
      ++ordinal;
    }
  }
  return ordinal;
}

static inline uint8_t jvsRoutingPlayerCountForSource(
    uint8_t source, const uint8_t* player_sources, uint8_t player_count) {
  if (!player_sources || source >= JVS_ROUTING_MAX_DEVICES) {
    return 0;
  }

  uint8_t count = 0;
  for (uint8_t index = 0; index < player_count; ++index) {
    if (player_sources[index] == source) {
      ++count;
    }
  }
  return count;
}

static inline uint8_t jvsRoutingChannelForSourceOrdinal(
    uint8_t source, uint8_t ordinal, const uint8_t* channel_sources,
    uint8_t channel_count) {
  if (!channel_sources || source >= JVS_ROUTING_MAX_DEVICES) {
    return JVS_ROUTING_INVALID_SOURCE;
  }

  for (uint8_t channel = 0; channel < channel_count; ++channel) {
    if (channel_sources[channel] == source) {
      if (ordinal == 0) {
        return channel;
      }
      --ordinal;
    }
  }
  return JVS_ROUTING_INVALID_SOURCE;
}

/*
 * A saved analog profile is captured from bus channels 0-3 and drives P1.
 * A cabinet has at most one analog player, so another player takes the
 * profile only as the first player of a different board (a linked cabinet),
 * reading that board's own channels in order.  Returns the bus channel for
 * profile channel `channel`, or JVS_ROUTING_INVALID_SOURCE.
 */
static inline uint8_t jvsRoutingConfiguredAnalogChannel(
    uint8_t player, uint8_t channel, const uint8_t* player_sources,
    uint8_t player_count, const uint8_t* channel_sources,
    uint8_t channel_count) {
  if (player == 0) {
    return channel < channel_count ? channel : JVS_ROUTING_INVALID_SOURCE;
  }
  if (!player_sources || player >= player_count) {
    return JVS_ROUTING_INVALID_SOURCE;
  }
  const uint8_t source = player_sources[player];
  if (source >= JVS_ROUTING_MAX_DEVICES || source == player_sources[0] ||
      jvsRoutingPlayerOrdinal(player, player_sources, player_count) != 0) {
    return JVS_ROUTING_INVALID_SOURCE;
  }
  return jvsRoutingChannelForSourceOrdinal(source, channel, channel_sources,
                                           channel_count);
}

static inline void jvsRoutingClearSources(uint8_t* player_sources,
                                          uint8_t player_count,
                                          uint8_t* channel_sources,
                                          uint8_t channel_count) {
  for (uint8_t index = 0; index < player_count; ++index) {
    player_sources[index] = JVS_ROUTING_INVALID_SOURCE;
  }
  for (uint8_t index = 0; index < channel_count; ++index) {
    channel_sources[index] = JVS_ROUTING_INVALID_SOURCE;
  }
}
