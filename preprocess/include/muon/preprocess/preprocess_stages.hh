#pragma once

namespace muon::preprocess {

// Explicitly registers all modular preprocess pipeline stages into muon::pipeline::StageRegistry:
// Fx3PacketFramer, Adas1128Decoder, PedestalSubtractor, CommonModeFilter,
// GasGainNormalizer, ZeroSuppressor, DirectChannelMapper, MuxStripResolver, HitCombiner.
void RegisterPreprocessStages();

}  // namespace muon::preprocess
