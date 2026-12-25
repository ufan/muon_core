#include "muon/io/data_sinks.hh"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <sstream>

#include <nanoarrow/nanoarrow.hpp>
#include <nanoarrow/nanoarrow_ipc.hpp>

namespace muon::io {

bool WriteTracksArrowIpcFile(const std::string& out_path,
                             const std::vector<ArrowExportTrackRow>& rows,
                             const std::string& coordinate_frame,
                             const std::string& pose_source,
                             const std::array<double, 3>& mount_rotation_deg,
                             const std::string& provenance_json,
                             std::string& error_out) {
  nanoarrow::UniqueSchema schema;
  ArrowSchemaInit(schema.get());
  constexpr int64_t kCols = 21;
  if (ArrowSchemaSetTypeStruct(schema.get(), kCols) != NANOARROW_OK) {
    error_out = "ArrowSchemaSetTypeStruct failed";
    return false;
  }
  struct ColDef {
    const char* name;
    ArrowType type;
  };
  static constexpr ColDef kDefs[kCols] = {
      {"event_key", NANOARROW_TYPE_UINT64},
      {"trigger_id", NANOARROW_TYPE_UINT32},
      {"timestamp_ns", NANOARROW_TYPE_UINT64},
      {"ref_z_mm", NANOARROW_TYPE_DOUBLE},
      {"x0_mm", NANOARROW_TYPE_DOUBLE},
      {"y0_mm", NANOARROW_TYPE_DOUBLE},
      {"kx", NANOARROW_TYPE_DOUBLE},
      {"ky", NANOARROW_TYPE_DOUBLE},
      {"theta_deg", NANOARROW_TYPE_DOUBLE},
      {"phi_deg", NANOARROW_TYPE_DOUBLE},
      {"rmse_mm", NANOARROW_TYPE_DOUBLE},
      {"chi2", NANOARROW_TYPE_DOUBLE},
      {"ndf", NANOARROW_TYPE_UINT16},
      {"n_planes", NANOARROW_TYPE_UINT16},
      {"quality_flags", NANOARROW_TYPE_UINT8},
      {"file_index", NANOARROW_TYPE_UINT32},
      {"source_file", NANOARROW_TYPE_STRING},
      {"utc_timestamp_ns", NANOARROW_TYPE_UINT64},
      {"timestamp_quality", NANOARROW_TYPE_STRING},
      {"frame_id", NANOARROW_TYPE_UINT8},
      {"exposure_epoch_idx", NANOARROW_TYPE_UINT32},
  };
  for (int64_t c = 0; c < kCols; ++c) {
    if (ArrowSchemaSetType(schema->children[c], kDefs[c].type) != NANOARROW_OK ||
        ArrowSchemaSetName(schema->children[c], kDefs[c].name) != NANOARROW_OK) {
      error_out = std::string("failed initializing Arrow column ") + kDefs[c].name;
      return false;
    }
  }
  {
    nanoarrow::UniqueBuffer meta_buf;
    if (ArrowMetadataBuilderInit(meta_buf.get(), nullptr) == NANOARROW_OK) {
      auto add_kv = [&](const char* k, const std::string& v) {
        if (!v.empty()) {
          (void)ArrowMetadataBuilderAppend(
              meta_buf.get(), ArrowCharView(k),
              ArrowStringView{v.data(), static_cast<int64_t>(v.size())});
        }
      };
      add_kv("muon.coordinate_frame", coordinate_frame);
      add_kv("muon.pose_source", pose_source);
      std::ostringstream mrot_ss;
      mrot_ss << mount_rotation_deg[0] << ',' << mount_rotation_deg[1] << ','
              << mount_rotation_deg[2];
      add_kv("muon.mount_rotation_deg", mrot_ss.str());
      add_kv("muon.provenance.v1", provenance_json);
      (void)ArrowSchemaSetMetadata(schema.get(),
                                   reinterpret_cast<const char*>(meta_buf->data));
    }
  }

  FILE* fp = std::fopen(out_path.c_str(), "wb");
  if (fp == nullptr) {
    error_out = "failed to open output Arrow file '" + out_path + "'";
    return false;
  }
  ArrowIpcOutputStream stream{};
  if (ArrowIpcOutputStreamInitFile(&stream, fp, /*close_on_release=*/1) != NANOARROW_OK) {
    std::fclose(fp);
    error_out = "ArrowIpcOutputStreamInitFile failed";
    return false;
  }
  nanoarrow::ipc::UniqueWriter writer;
  if (ArrowIpcWriterInit(writer.get(), &stream) != NANOARROW_OK) {
    error_out = "ArrowIpcWriterInit failed";
    return false;
  }
  ArrowError aerr{};
  if (ArrowIpcWriterStartFile(writer.get(), &aerr) != NANOARROW_OK ||
      ArrowIpcWriterWriteSchema(writer.get(), schema.get(), &aerr) != NANOARROW_OK) {
    error_out = std::string("Arrow IPC start/schema failed: ") + aerr.message;
    return false;
  }

  constexpr std::size_t kBatchSize = 65536U;
  for (std::size_t start = 0; start < rows.size(); start += kBatchSize) {
    const std::size_t end = std::min(rows.size(), start + kBatchSize);
    nanoarrow::UniqueArray array;
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), &aerr) != NANOARROW_OK ||
        ArrowArrayStartAppending(array.get()) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayInit failed: ") + aerr.message;
      return false;
    }
    for (std::size_t i = start; i < end; ++i) {
      const auto& row = rows[i];
      const auto& t = row.track;
      const double rmse_tot = std::hypot(t.rmse_x_mm, t.rmse_y_mm);
      const std::uint64_t n_planes =
          static_cast<std::uint64_t>(t.n_layers_x) + static_cast<std::uint64_t>(t.n_layers_y);
      int rc = ArrowArrayAppendUInt(array->children[0], t.event_key);
      rc |= ArrowArrayAppendUInt(array->children[1], t.trigger_id);
      rc |= ArrowArrayAppendUInt(array->children[2], t.t0_ns);
      rc |= ArrowArrayAppendDouble(array->children[3], t.ref_z_mm);
      rc |= ArrowArrayAppendDouble(array->children[4], t.x0_mm);
      rc |= ArrowArrayAppendDouble(array->children[5], t.y0_mm);
      rc |= ArrowArrayAppendDouble(array->children[6], t.kx);
      rc |= ArrowArrayAppendDouble(array->children[7], t.ky);
      rc |= ArrowArrayAppendDouble(array->children[8], t.theta_deg);
      rc |= ArrowArrayAppendDouble(array->children[9], t.phi_deg);
      rc |= ArrowArrayAppendDouble(array->children[10], rmse_tot);
      rc |= ArrowArrayAppendDouble(array->children[11], t.chi2);
      rc |= ArrowArrayAppendUInt(array->children[12], t.ndf);
      rc |= ArrowArrayAppendUInt(array->children[13], n_planes);
      rc |= ArrowArrayAppendUInt(array->children[14], t.quality_flags);
      rc |= ArrowArrayAppendUInt(array->children[15], row.file_index);
      rc |= ArrowArrayAppendString(
          array->children[16],
          ArrowStringView{row.source_file.data(), static_cast<int64_t>(row.source_file.size())});
      rc |= ArrowArrayAppendUInt(array->children[17], row.utc_timestamp_ns);
      rc |= ArrowArrayAppendString(
          array->children[18],
          ArrowStringView{row.timestamp_quality.data(),
                          static_cast<int64_t>(row.timestamp_quality.size())});
      rc |= ArrowArrayAppendUInt(array->children[19], t.frame_id);
      rc |= ArrowArrayAppendUInt(array->children[20], t.exposure_epoch_idx);
      rc |= ArrowArrayFinishElement(array.get());
      if (rc != NANOARROW_OK) {
        error_out = "ArrowArrayAppend failed";
        return false;
      }
    }
    if (ArrowArrayFinishBuildingDefault(array.get(), &aerr) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayFinishBuilding failed: ") + aerr.message;
      return false;
    }
    ArrowArrayView view{};
    if (ArrowArrayViewInitFromSchema(&view, schema.get(), &aerr) != NANOARROW_OK) {
      error_out = std::string("ArrowArrayViewInit failed: ") + aerr.message;
      return false;
    }
    if (ArrowArrayViewSetArray(&view, array.get(), &aerr) != NANOARROW_OK ||
        ArrowIpcWriterWriteArrayView(writer.get(), &view, &aerr) != NANOARROW_OK) {
      ArrowArrayViewReset(&view);
      error_out = std::string("ArrowIpcWriterWriteArrayView failed: ") + aerr.message;
      return false;
    }
    ArrowArrayViewReset(&view);
  }

  if (ArrowIpcWriterWriteArrayView(writer.get(), nullptr, &aerr) != NANOARROW_OK ||
      ArrowIpcWriterFinalizeFile(writer.get(), &aerr) != NANOARROW_OK) {
    error_out = std::string("ArrowIpcWriterFinalizeFile failed: ") + aerr.message;
    return false;
  }
  return true;
}

bool InspectArrowIpcFile(const std::string& arrow_path,
                         ArrowIpcInspectSummary& out,
                         std::string& error_out) {
  error_out.clear();
  out = ArrowIpcInspectSummary{};
  out.file_path = arrow_path;
  std::error_code ec;
  out.byte_size = static_cast<std::uint64_t>(std::filesystem::file_size(arrow_path, ec));

  FILE* fp = std::fopen(arrow_path.c_str(), "rb");
  if (fp == nullptr) {
    error_out = "InspectArrowIpcFile: failed to open '" + arrow_path + "'";
    return false;
  }
  // Arrow IPC File format begins with 8-byte header "ARROW1\0\0" followed by
  // encapsulated IPC Stream messages (Schema + RecordBatches + EOS) and Footer.
  // Seek past the 8-byte magic if present so ArrowIpcArrayStreamReader decodes
  // the encapsulated IPC stream cleanly, while still supporting raw IPC streams.
  char magic[8]{};
  if (std::fread(magic, 1, sizeof(magic), fp) == sizeof(magic) &&
      std::memcmp(magic, "ARROW1\0\0", sizeof(magic)) == 0) {
    // File offset is now 8, right at the encapsulated IPC Schema message.
  } else {
    std::rewind(fp);
  }
  ArrowIpcInputStream stream{};
  if (ArrowIpcInputStreamInitFile(&stream, fp, /*close_on_release=*/1) != NANOARROW_OK) {
    std::fclose(fp);
    error_out = "ArrowIpcInputStreamInitFile failed";
    return false;
  }
  nanoarrow::ipc::UniqueDecoder decoder;
  ArrowError aerr{};
  ArrowArrayStream array_stream{};
  if (ArrowIpcArrayStreamReaderInit(&array_stream, &stream, nullptr) != NANOARROW_OK) {
    error_out = "ArrowIpcArrayStreamReaderInit failed on '" + arrow_path + "'";
    return false;
  }

  nanoarrow::UniqueSchema schema;
  if (ArrowArrayStreamGetSchema(&array_stream, schema.get(), &aerr) != NANOARROW_OK) {
    ArrowArrayStreamRelease(&array_stream);
    error_out = std::string("Arrow get_schema failed: ") + aerr.message;
    return false;
  }
  for (int64_t i = 0; i < schema->n_children; ++i) {
    if (schema->children[i] != nullptr && schema->children[i]->name != nullptr) {
      out.column_names.emplace_back(schema->children[i]->name);
    }
  }
  if (schema->metadata != nullptr) {
    ArrowMetadataReader mreader{};
    if (ArrowMetadataReaderInit(&mreader, schema->metadata) == NANOARROW_OK) {
      ArrowStringView key{};
      ArrowStringView val{};
      while (ArrowMetadataReaderRead(&mreader, &key, &val) == NANOARROW_OK) {
        const std::string_view ks(key.data != nullptr ? key.data : "",
                                  static_cast<std::size_t>(key.size_bytes));
        const std::string vs(val.data != nullptr ? val.data : "",
                             static_cast<std::size_t>(val.size_bytes));
        if (ks == "muon.coordinate_frame") out.coordinate_frame = vs;
        else if (ks == "muon.pose_source") out.pose_source = vs;
        else if (ks == "muon.provenance.v1") out.provenance_json = vs;
      }
    }
  }

  while (true) {
    nanoarrow::UniqueArray batch;
    if (ArrowArrayStreamGetNext(&array_stream, batch.get(), &aerr) != NANOARROW_OK) {
      ArrowArrayStreamRelease(&array_stream);
      error_out = std::string("Arrow get_next failed: ") + aerr.message;
      return false;
    }
    if (batch->release == nullptr) {
      break;
    }
    out.row_count += static_cast<std::uint64_t>(batch->length);
  }
  ArrowArrayStreamRelease(&array_stream);
  return true;
}

}  // namespace muon::io
