#pragma once
// Ride-through (ride_through.cpp, playout.cpp, redundancy.cpp): a host stall no longer stops a client's world.
#include <cstdint>

// playout.cpp: borrowing is installed (playout on, [net] ride_through, every game function it calls mapped).
bool playout_ride_ready();
// playout.cpp (client, update thread): the newest host tick applied and whether this client is simulating ahead of it
// (borrowed ticks). False while no session is being played.
bool playout_ride_ticks(uint32_t& newest_real, uint32_t& last_simulated);
// playout.cpp: inside the client's apply of a queued host tick (the game's or a late one), its tick number.
bool playout_applying_tick(uint32_t& tick);
// playout.cpp -> ride_through.cpp: forget every body's host poses (session over or restarted).
void ride_clear_samples();

// ride_through.cpp: [net] ride_through (client borrows ticks and carries host-driven bodies on through a gap).
bool ride_client_on();
// Client: the host said within the last 3 s that it makes up the ticks a stall cost it (redundancy kRideHost).
bool ride_host_catches_up();
bool ride_host_catches_up_before(unsigned long silent_ms); // as it was when a silence of silent_ms began
void ride_on_host_flags(uint8_t flags); // redundancy.cpp, network thread (client)
// Host: catch-up installed ([net] host_catchup); whether every player in the session rides through (redundancy.cpp,
// network thread); the flags sent to them (bit 0: stalls are made up now).
bool ride_host_on();
void ride_set_peers(bool all_ride, int peers);
uint8_t ride_host_flags();
