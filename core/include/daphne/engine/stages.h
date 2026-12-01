#pragma once
// Processing-chain stages from the settings.

#include <memory>
#include <vector>

#include "daphne/dsp/channel.h"
#include "daphne/dsp/crossfeed.h"
#include "daphne/dsp/eq.h"
#include "daphne/dsp/external.h"
#include "daphne/engine/settings.h"

namespace daphne {

std::vector<dsp::PeqBand> peq_bands(const EqSettings& s);

// EQ parameters for the rate the EQ runs at: the sections, the automatic preamp (a manual one
// only lowers it), on when enabled with at least one enabled band. room_db: what the gain stage before the EQ
// already takes off (the digital volume): the automatic preamp lowers only what is left over, as MIKU's own core
// does, so a boost stays audible while the volume leaves room for it.
std::unique_ptr<dsp::PeqParams> make_peq_params(const EqSettings& s, double fs, double room_db = 0.0);

void configure_crossfeed(dsp::Crossfeed& c, const CrossfeedSettings& s);

void configure_channel(dsp::Channel& c, const ChannelSettings& s);

// The channel stage changes the samples with these settings (a limiter counts: it may lower peaks).
bool channel_on(const ChannelSettings& s);

// The host's stage (s.stage) with the volume the gain stage applies before it (its compressor divides it out).
void configure_stage(dsp::External& e, const Settings& s);

// The gain stage's level: digital volume plus the track's headroom.
inline double gain_db(const Settings& s) {
    return (s.volume.mode == VolumeMode::Digital ? s.volume.db : 0.0) + s.headroom_db;
}

}  // namespace daphne
