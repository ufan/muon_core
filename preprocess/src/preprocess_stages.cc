#include "muon/preprocess/preprocess_stages.hh"

#include <mutex>

#include "planar/direct_channel_mapper.hh"
#include "planar/hit_combiner.hh"
#include "planar/mux_strip_resolver.hh"
#include "readout/fx3/adas1128_decoder.hh"
#include "readout/fx3/fx3_packet_framer.hh"
#include "stages/common_mode_filter.hh"
#include "stages/gas_gain_normalizer.hh"
#include "stages/pedestal_subtractor.hh"
#include "stages/zero_suppressor.hh"

namespace muon::preprocess {
namespace {

struct AutoPreprocessRegistrar {
  AutoPreprocessRegistrar() { RegisterPreprocessStages(); }
} g_auto_preprocess_registrar;

}  // namespace

void RegisterPreprocessStages() {
  static std::once_flag once;
  std::call_once(once, []() {
    RegisterFx3PacketFramerStage();
    RegisterAdas1128DecoderStage();
    RegisterPedestalSubtractorStage();
    RegisterCommonModeFilterStage();
    RegisterGasGainNormalizerStage();
    RegisterZeroSuppressorStage();
    RegisterDirectChannelMapperStage();
    RegisterMuxStripResolverStage();
    RegisterHitCombinerStage();
  });
}

}  // namespace muon::preprocess
