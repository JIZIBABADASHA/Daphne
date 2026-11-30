#pragma once
// Processing-chain stages from the settings.

#include <memory>
#include <vector>

#include "daphne/dsp/channel.h"
#include "daphne/dsp/crossfeed.h"
#include "daphne/dsp/eq.h"
#include "daphne/dsp/pro.h"
#include "daphne/engine/settings.h"

namespace daphne {

std::vector<dsp::PeqBand> peq_bands(const EqSettings& s);

// EQ parameters for the rate the EQ runs at: the sections, the automatic preamp (a manual one
// only lowers it), on when enabled with at least one enabled band.
std::unique_ptr<dsp::PeqParams> make_peq_params(const EqSettings& s, double fs);

void configure_crossfeed(dsp::Crossfeed& c, const CrossfeedSettings& s);

void configure_channel(dsp::Channel& c, const ChannelSettings& s);

void configure_pro(dsp::Pro& p, const ProSettings& s);

// The pro stage changes the samples with these settings.
bool pro_on(const ProSettings& s);

// The channel stage changes the samples with these settings (a limiter counts: it may lower peaks).
bool channel_on(const ChannelSettings& s);

// The gain stage's level: digital volume plus the track's headroom.
inline double gain_db(const Settings& s) {
    return (s.volume.mode == VolumeMode::Digital ? s.volume.db : 0.0) + s.headroom_db;
}

}  // namespace daphne
