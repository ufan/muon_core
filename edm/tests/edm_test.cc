#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <thread>
#include <vector>

#include "muon/edm/batch_frame.hh"
#include "muon/edm/canonical_tracks.hh"
#include "muon/edm/column_schema.hh"
#include "muon/edm/flat_table.hh"
#include "muon/edm/ids.hh"
#include "muon/edm/planar_edm.hh"
#include "muon/edm/provenance.hh"
#include "muon/edm/readout_edm.hh"
#include "muon/edm/sha256.hh"
#include "muon/edm/time.hh"
#include "muon/edm/tpc_edm.hh"

namespace {

using namespace muon::edm;

TEST_CASE("EDM ID bitpacking matches ElecID32 and DetID32 layout", "[edm]") {
  const auto eid = MakeElecId32(3U, 1U, 127U);
  REQUIRE(ElecIdAdm(eid) == 3U);
  REQUIRE(ElecIdChip(eid) == 1U);
  REQUIRE(ElecIdChannel(eid) == 127U);

  const auto fx3_eid = MakeFx3ElecId(3U, 1U, 127U);
  REQUIRE(fx3_eid == eid);
  REQUIRE(Fx3ElecIdAdm(fx3_eid) == 3U);
  REQUIRE(Fx3ElecIdChip(fx3_eid) == 1U);
  REQUIRE(Fx3ElecIdCh(fx3_eid) == 127U);

  const auto gen_eid = MakeElecId32(12U, 7U, 511U);
  REQUIRE(ElecIdBoard(gen_eid) == 12U);
  REQUIRE(ElecIdGroup(gen_eid) == 7U);
  REQUIRE(ElecIdChannel16(gen_eid) == 511U);

  const auto did = MakeDetId32(2, 'Y', 255);
  REQUIRE(DetIdLayer(did) == 2);
  REQUIRE(DetIdAxis(did) == 'Y');
  REQUIRE(DetIdStrip(did) == 255);
  REQUIRE(DetIdSubdetKind(did) == SubdetKind::kPlanarStrip);
  // Preserve bit-for-bit compatibility for planar X/Y DetID32.
  REQUIRE(did == ((2U << 24U) | (1U << 23U) | 255U));

  const auto tpc_did = MakeDetId32(0, 'P', 1024, SubdetKind::kTpcPad);
  REQUIRE(IsValidDetId32(tpc_did));
  REQUIRE(DetIdSubdetKind(tpc_did) == SubdetKind::kTpcPad);
  REQUIRE(DetIdAxis(tpc_did) == 'P');
  REQUIRE(DetIdElement(tpc_did) == 1024U);

  const auto u_did = MakeDetId32(1, 'U', 42, SubdetKind::kPlanarStrip);
  const auto v_did = MakeDetId32(1, 'V', 43, SubdetKind::kPixel);
  REQUIRE(DetIdAxis(u_did) == 'U');
  REQUIRE(DetIdAxis(v_did) == 'V');
  REQUIRE(DetIdSubdetKind(v_did) == SubdetKind::kPixel);
  REQUIRE(DetIdElement(v_did) == 43U);
}

TEST_CASE("FlatTable CSR slicing, capacity retention, and binary roundtrip", "[edm]") {
  FlatTable<SpacePoint> table;
  table.reserve(8, 2);

  table.begin_event();
  SpacePoint sp0;
  sp0.event_key = 100U;
  sp0.layer = 0;
  sp0.x_mm = -12.5;
  sp0.y_mm = 42.0;
  sp0.z_mm = 150.0;
  sp0.x_cluster = OneToOne<Cluster1D>{0U};
  sp0.y_cluster = OneToOne<Cluster1D>{1U};
  table.push_back(sp0);
  table.end_event();

  table.begin_event();
  SpacePoint sp1;
  sp1.event_key = 200U;
  sp1.layer = 1;
  sp1.x_mm = 8.25;
  sp1.y_mm = -5.5;
  sp1.z_mm = 0.0;
  sp1.x_cluster = OneToOne<Cluster1D>{2U};
  sp1.y_cluster = OneToOne<Cluster1D>{3U};
  table.push_back(sp1);
  table.end_event();

  REQUIRE(table.EventCount() == 2U);
  REQUIRE(table.RowCount() == 2U);
  REQUIRE(table.event_slice(0).size == 1U);
  REQUIRE(table.event_slice(1)[0].x_mm == Catch::Approx(8.25));

  std::vector<std::byte> encoded;
  REQUIRE(table.SerializeBinary(encoded));

  FlatTable<SpacePoint> decoded;
  std::size_t consumed = 0U;
  REQUIRE(decoded.DeserializeBinary(encoded.data(), encoded.size(), consumed));
  REQUIRE(consumed == encoded.size());
  REQUIRE(decoded.RowCount() == 2U);
  REQUIRE(decoded.EventCount() == 2U);
  REQUIRE(decoded[0].x_cluster.index == 0U);
  REQUIRE(decoded[1].y_cluster.index == 3U);
  REQUIRE(decoded[1].z_mm == Catch::Approx(0.0));

  const std::size_t cap_before = table.rows().capacity();
  table.clear_keep_capacity();
  REQUIRE(table.RowCount() == 0U);
  REQUIRE(table.EventCount() == 0U);
  REQUIRE(table.rows().capacity() == cap_before);
}

TEST_CASE("FrameDepot recycles FrameLease without leaks and preserves column capacity", "[edm]") {
  RegisterBuiltinEdmColumns();

  BatchSchema schema;
  std::string err;
  const SlotId digi_slot =
      schema.DeclareColumn("digis.raw", RawDigi::kTypeName, "decoder", &err);
  REQUIRE(digi_slot != kInvalidSlotId);
  REQUIRE(schema.DeclareColumn("digis.raw", CalibDigi::kTypeName, "other", &err) ==
          kInvalidSlotId);
  REQUIRE(!schema.ClaimWriter("digis.raw", "other_writer", &err));

  std::atomic<int> recycle_pulses{0};
  {
    FrameDepot depot(2U, schema, DepotKind::kReadout);
    depot.SetOnRecycle([&]() { recycle_pulses.fetch_add(1, std::memory_order_relaxed); });

    REQUIRE(depot.capacity() == 2U);
    REQUIRE(depot.available() == 2U);

    FrameLease lease1 = depot.TryAcquire();
    REQUIRE(lease1.valid());
    REQUIRE(lease1.ref_count() == 1U);
    lease1->set_batch_id(77U);

    auto& col = lease1->MutableColumn<RawDigi>(digi_slot);
    col.reserve(64U);
    RawDigi d;
    d.adc_raw = 16000U;
    col.push_back(d);
    REQUIRE(lease1->SlotStaged(digi_slot));
    REQUIRE(!lease1->SlotWritten(digi_slot));
    lease1->CommitSlotWritten(digi_slot);
    REQUIRE(lease1->SlotWritten(digi_slot));

    FrameLease copy = lease1;
    REQUIRE(copy.ref_count() == 2U);

    FrameLease lease2 = depot.TryAcquire();
    REQUIRE(lease2.valid());
    REQUIRE(!depot.TryAcquire().valid());

    lease1.reset();
    REQUIRE(copy.ref_count() == 1U);
    REQUIRE(depot.available() == 0U);

    copy.reset();
    REQUIRE(depot.available() == 1U);
    REQUIRE(recycle_pulses.load() == 1);

    FrameLease recycled = depot.TryAcquire();
    REQUIRE(recycled.valid());
    REQUIRE(recycled->ConstColumn<RawDigi>(digi_slot).RowCount() == 0U);
    REQUIRE(recycled->ConstColumn<RawDigi>(digi_slot).rows().capacity() >= 64U);
  }
  REQUIRE(recycle_pulses.load() >= 2);
}

TEST_CASE("Sha256 and HostTimestamp delegate cleanly without DAQ headers", "[edm]") {
  const auto ts = CaptureHostTimestamp();
  REQUIRE(ts.mono_ns > 0U);
  REQUIRE(!ts.boot_id.empty());

  const auto h = ComputeSha256Hex("muon-v3-edm");
  REQUIRE(h.size() == 64U);

  const std::byte msg[] = {std::byte{0xAA}, std::byte{0x55}};
  REQUIRE(ComputeCrc32Mpeg2(msg, 2U) != 0U);
}

TEST_CASE("FrameLease safely outlives FrameDepot destruction without UAF or UB", "[edm]") {
  RegisterBuiltinEdmColumns();

  BatchSchema schema;
  std::string err;
  const SlotId digi_slot =
      schema.DeclareColumn("digis.raw", RawDigi::kTypeName, "decoder", &err);
  REQUIRE(digi_slot != kInvalidSlotId);

  FrameLease ext_a;
  FrameLease ext_b;
  {
    FrameDepot depot(2U, schema, DepotKind::kReadout);
    ext_a = depot.TryAcquire();
    REQUIRE(ext_a.valid());
    ext_a->set_batch_id(42U);
    ext_a->set_seq_no(7U);
    ext_a->set_event_key(99U);

    auto& col = ext_a->MutableColumn<RawDigi>(digi_slot);
    RawDigi d;
    d.adc_raw = 12345U;
    d.adm = 2U;
    d.chip = 4U;
    d.ch = 11U;
    col.push_back(d);
    REQUIRE(!ext_a->SlotWritten(digi_slot));
    ext_a->CommitSlotWritten(digi_slot);
    ext_a->FreezeHeader();
    REQUIRE_THROWS_AS(ext_a->set_batch_id(99U), std::logic_error);
    REQUIRE_THROWS_AS(ext_a->set_run_id("mutated"), std::logic_error);

    ext_b = ext_a;
    REQUIRE(ext_a.ref_count() == 2U);
    REQUIRE(depot.active_leases() == 1U);
  }  // FrameDepot destroyed here while ext_a and ext_b remain live!

  REQUIRE(ext_a.valid());
  REQUIRE(ext_b.valid());
  REQUIRE(ext_a.ref_count() == 2U);
  REQUIRE(ext_a.batch_id() == 42U);
  REQUIRE(ext_b.seq_no() == 7U);
  REQUIRE(ext_b.event_key() == 99U);
  REQUIRE(ext_b->SlotWritten(digi_slot));
  REQUIRE(ext_b->ConstColumn<RawDigi>(digi_slot).RowCount() == 1U);
  REQUIRE(ext_b->ConstColumn<RawDigi>(digi_slot)[0].adc_raw == 12345U);

  // Concurrent copies and drops after FrameDepot destruction.
  std::vector<std::thread> readers;
  for (int i = 0; i < 4; ++i) {
    readers.emplace_back([ext_a, digi_slot]() {
      for (int iter = 0; iter < 50; ++iter) {
        FrameLease local_copy = ext_a;
        REQUIRE(local_copy.valid());
        REQUIRE(local_copy->ConstColumn<RawDigi>(digi_slot)[0].adc_raw == 12345U);
      }
    });
  }
  for (auto& t : readers) {
    t.join();
  }

  ext_a.reset();
  REQUIRE(!ext_a.valid());
  REQUIRE(ext_b.valid());
  REQUIRE(ext_b.ref_count() == 1U);
  REQUIRE(ext_b->ConstColumn<RawDigi>(digi_slot)[0].ch == 11U);

  ext_b.reset();
  REQUIRE(!ext_b.valid());
}

TEST_CASE("Modular EDM WaveformDigi, TpcHit3D, upgraded SpacePoint3D/Track3D, and reflection",
          "[edm]") {
  RegisterBuiltinEdmColumns();
  const auto& reg = ColumnSchemaRegistry::Instance();
  REQUIRE(reg.HasType(WaveformDigi::kTypeName));
  REQUIRE(reg.HasType(TpcHit3D::kTypeName));
  REQUIRE(reg.HasType(SpacePoint3D::kTypeName));
  REQUIRE(reg.HasType(Track3D::kTypeName));

  FlatTable<WaveformDigi> wf;
  WaveformDigi wd;
  wd.event_key = 7U;
  wd.timestamp_ns = 123456ULL;
  wd.elec_id = MakeElecId32(1U, 2U, 300U);
  wd.peak_adc = 950.5f;
  wd.integral_adc = 3200.0f;
  wd.sample_count = 64U;
  wf.push_back(wd);

  std::vector<std::byte> encoded;
  REQUIRE(wf.SerializeBinary(encoded));
  FlatTable<WaveformDigi> wf_dec;
  std::size_t consumed = 0U;
  REQUIRE(wf_dec.DeserializeBinary(encoded.data(), encoded.size(), consumed));
  REQUIRE(consumed == encoded.size());
  REQUIRE(wf_dec.RowCount() == 1U);
  REQUIRE(wf_dec[0].elec_id == MakeElecId32(1U, 2U, 300U));
  REQUIRE(wf_dec[0].sample_count == 64U);

  FlatTable<TpcHit3D> tpc;
  TpcHit3D th;
  th.det_id = MakeDetId32(0, 'P', 42, SubdetKind::kTpcPad);
  th.sector = 1U;
  th.pad_row = 3U;
  th.pad_col = 4U;
  th.x_mm = 10.0;
  th.y_mm = -4.0;
  th.z_mm = 120.5;
  th.charge_fc = 45.0f;
  tpc.push_back(th);

  struct CountingVisitor final : ReflectedRowVisitor {
    std::size_t rows{0};
    std::size_t fields{0};
    void BeginRow(std::size_t) override { ++rows; }
    void VisitBool(const char*, bool) override { ++fields; }
    void VisitChar(const char*, char) override { ++fields; }
    void VisitInt64(const char*, std::int64_t) override { ++fields; }
    void VisitUint64(const char*, std::uint64_t) override { ++fields; }
    void VisitDouble(const char*, double) override { ++fields; }
    void VisitString(const char*, std::string_view) override { ++fields; }
    void VisitOneToOne(const char*, std::uint32_t) override { ++fields; }
    void VisitOneToMany(const char*, std::uint32_t, std::uint32_t) override { ++fields; }
    void EndRow(std::size_t) override {}
  } visitor;
  tpc.VisitRows(10U, visitor);
  REQUIRE(visitor.rows == 1U);
  REQUIRE(visitor.fields == 13U);

  FlatTable<Track> trk_tbl;
  Track trk{};
  trk.event_key = 99U;
  trk.exposure_epoch_idx = 3U;
  trk_tbl.push_back(trk);
  std::vector<std::byte> trk_bytes;
  REQUIRE(trk_tbl.SerializeBinary(trk_bytes));
  FlatTable<Track> trk_dec;
  std::size_t trk_consumed = 0U;
  REQUIRE(trk_dec.DeserializeBinary(trk_bytes.data(), trk_bytes.size(), trk_consumed));
  REQUIRE(trk_dec.RowCount() == 1U);
  REQUIRE(trk_dec[0].exposure_epoch_idx == 3U);

  RunProvenanceV1 prov{};
  REQUIRE(prov.schema == "muon.provenance.v1");
}

}  // namespace
