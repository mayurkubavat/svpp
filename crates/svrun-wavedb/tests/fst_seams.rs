//! Feature-gated (`--features fst`) FST round-trip & Evidence Packet integration tests.
#![cfg(feature = "fst")]
#![allow(clippy::unwrap_used, clippy::expect_used, clippy::panic)]

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use fst_writer::{
    open_fst, FstFileType, FstInfo, FstScopeType, FstSignalType, FstVarDirection, FstVarType,
};
use svrun_wavedb::{
    diff_traces, EvidenceKind, EvidencePayload, TraceMapping, WaveDb, WindowQueryOptions,
};

struct TempFstFile {
    path: PathBuf,
}

impl TempFstFile {
    fn new(stem: &str) -> Self {
        static NEXT_ID: AtomicU64 = AtomicU64::new(0);
        let dir = PathBuf::from(env!("CARGO_TARGET_TMPDIR"));
        std::fs::create_dir_all(&dir).unwrap();
        let pid = std::process::id();
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap_or_default()
            .as_nanos();
        let seq = NEXT_ID.fetch_add(1, Ordering::Relaxed);
        let clean_stem = stem.strip_suffix(".fst").unwrap_or(stem);
        Self {
            path: dir.join(format!("{clean_stem}_{pid}_{nanos}_{seq}.fst")),
        }
    }
}

impl AsRef<Path> for TempFstFile {
    fn as_ref(&self) -> &Path {
        &self.path
    }
}

impl Drop for TempFstFile {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.path);
    }
}

#[test]
fn fst_round_trip_wide_4state_aliases_real_and_seams() {
    let path = TempFstFile::new("svrun_wavedb_roundtrip");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-wavedb-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };

    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let clk_h = hdr
            .var(
                "clk",
                FstSignalType::bit_vec(1),
                FstVarType::Wire,
                FstVarDirection::Input,
                None,
            )
            .unwrap();
        let wide_h = hdr
            .var(
                "wide_bus",
                FstSignalType::bit_vec(96),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let _alias_h = hdr
            .var(
                "wide_alias",
                FstSignalType::bit_vec(96),
                FstVarType::Wire,
                FstVarDirection::Implicit,
                Some(wide_h),
            )
            .unwrap();
        let real_h = hdr
            .var(
                "volt",
                FstSignalType::real(),
                FstVarType::Real,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();

        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(clk_h, b"0").unwrap();
        let init_96 = "0".repeat(96);
        writer.signal_change(wide_h, init_96.as_bytes()).unwrap();
        writer
            .signal_change(real_h, &1.25f64.to_le_bytes())
            .unwrap();

        writer.time_change(10).unwrap();
        writer.signal_change(clk_h, b"1").unwrap();
        let x_96 = format!("{}xz01", "0".repeat(92));
        writer.signal_change(wide_h, x_96.as_bytes()).unwrap();

        writer.time_change(20).unwrap();
        writer.signal_change(clk_h, b"0").unwrap();
        writer
            .signal_change(real_h, &2.50f64.to_le_bytes())
            .unwrap();
        writer.finish().unwrap();
    }

    let db = WaveDb::from_fst_file(&path).unwrap();
    assert_eq!(db.timescale_exponent(), -9);
    assert_eq!(db.end_time(), 20);

    let inspect = db.inspect_state("top.*", 15, 16);
    assert_eq!(inspect.kind, EvidenceKind::InspectState);
    assert_eq!(inspect.status, "ok");
    let EvidencePayload::InspectState(p) = &inspect.payload else {
        panic!("expected InspectState");
    };
    let wide = p.signals.iter().find(|s| s.path == "top.wide_bus").unwrap();
    let alias = p
        .signals
        .iter()
        .find(|s| s.path == "top.wide_alias")
        .unwrap();
    assert_eq!(wide.width, 96);
    assert!(wide.has_x);
    assert!(wide.has_z);
    assert_eq!(wide.xz_bits, vec![2, 3]);
    assert_eq!(alias.value, wide.value);

    let volt = p.signals.iter().find(|s| s.path == "top.volt").unwrap();
    assert_eq!(volt.value, "1.25");

    let x_pkt = db.find_x_origin("top.wide_bus", 20);
    let EvidencePayload::FindXOrigin(xp) = &x_pkt.payload else {
        panic!("expected FindXOrigin");
    };
    assert!(xp.found);
    assert_eq!(xp.origin_time, Some(10));

    let win = db.query_wave_window(&[], 0, 20, &WindowQueryOptions::default());
    assert_eq!(win.kind, EvidenceKind::QueryWaveWindow);

    let self_diff = diff_traces(&db, &db, &TraceMapping::default());
    let EvidencePayload::DiffTraces(dp) = &self_diff.payload else {
        panic!("expected DiffTraces");
    };
    assert!(dp.equivalent);

    // Also test in-memory FST cursor reading
    let bytes = std::fs::read(&path).unwrap();
    let mem_db = WaveDb::from_fst_reader(std::io::Cursor::new(bytes)).unwrap();
    assert_eq!(mem_db.signal_count(), db.signal_count());
}

#[test]
fn fst_corrupt_truncated_and_bitflipped_inputs_return_error_without_panicking() {
    let zeros = vec![0u8; 128];
    assert!(WaveDb::from_fst_reader(std::io::Cursor::new(zeros)).is_err());

    let path = TempFstFile::new("svrun_wavedb_corrupt_probe");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let a = hdr
            .var(
                "a",
                FstSignalType::bit_vec(8),
                FstVarType::Wire,
                FstVarDirection::Input,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(a, b"00001111").unwrap();
        writer.time_change(10).unwrap();
        writer.signal_change(a, b"11110000").unwrap();
        writer.finish().unwrap();
    }

    let valid_bytes = std::fs::read(&path).unwrap();
    drop(path);
    assert!(valid_bytes.len() > 32);

    // Truncate at multiple byte offsets
    for &cut in &[0usize, 8, 32, valid_bytes.len() / 2, valid_bytes.len() - 5] {
        if cut < valid_bytes.len() {
            let res = WaveDb::from_fst_reader(std::io::Cursor::new(&valid_bytes[..cut]));
            assert!(res.is_err(), "truncated FST at {cut} should error");
        }
    }

    // Flip every byte across header & blocks — must never panic or OOM-abort
    for pos in 0..valid_bytes.len() {
        let mut mutated = valid_bytes.clone();
        mutated[pos] ^= 0xff;
        let _ = WaveDb::from_fst_reader(std::io::Cursor::new(mutated));
    }

    // Crafted FST header with huge untrusted max_handle must return Err cleanly (no OOM)
    let mut oom_header_fst = valid_bytes;
    // Header block starts at byte 0: block_tpe(1) + section_len(8) + start(8) + end(8) + endian(8) + mem(8) + scope_cnt(8) + var_cnt(8) + max_handle(8)
    // max_handle is at bytes 57..65.
    if oom_header_fst.len() >= 65 {
        oom_header_fst[57..65].copy_from_slice(&u64::MAX.to_be_bytes());
        assert!(WaveDb::from_fst_reader(std::io::Cursor::new(oom_header_fst)).is_err());
    }
}

#[test]
fn fst_preserves_space_separated_bus_slices_without_colliding() {
    let path = TempFstFile::new("svrun_wavedb_split_slices");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let lo_h = hdr
            .var(
                "bus [7:0]",
                FstSignalType::bit_vec(8),
                FstVarType::Wire,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let hi_h = hdr
            .var(
                "bus [15:8]",
                FstSignalType::bit_vec(8),
                FstVarType::Wire,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let single_h = hdr
            .var(
                "single [3:0]",
                FstSignalType::bit_vec(4),
                FstVarType::Wire,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(lo_h, b"10101010").unwrap();
        writer.signal_change(hi_h, b"01010101").unwrap();
        writer.signal_change(single_h, b"1100").unwrap();
        writer.time_change(10).unwrap();
        writer.signal_change(lo_h, b"11110000").unwrap();
        writer.finish().unwrap();
    }

    let db = WaveDb::from_fst_file(&path).unwrap();
    drop(path);

    assert_eq!(db.signal_count(), 3);
    let lo = db.signal_id("top.bus[7:0]").unwrap();
    let hi = db.signal_id("top.bus[15:8]").unwrap();
    let single = db.signal_id("top.single[3:0]").unwrap();
    assert_eq!(db.signal_id("top.bus"), None);
    assert_eq!(db.signal_id("top.single"), Some(single));
    assert_eq!(db.value_at(lo, 0).unwrap().format_bin(), "10101010");
    assert_eq!(db.value_at(lo, 10).unwrap().format_bin(), "11110000");
    assert_eq!(db.value_at(hi, 0).unwrap().format_bin(), "01010101");
    assert_eq!(db.value_at(single, 0).unwrap().format_bin(), "1100");
}

fn crc32_ieee(data: &[u8]) -> u32 {
    let mut crc = 0xffff_ffffu32;
    for &b in data {
        crc ^= u32::from(b);
        for _ in 0..8 {
            let mask = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xedb8_8320 & mask);
        }
    }
    !crc
}

fn encode_gzip_stored(data: &[u8]) -> Vec<u8> {
    let mut gz = vec![0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 255];
    if data.is_empty() {
        gz.push(1);
        gz.extend_from_slice(&0u16.to_le_bytes());
        gz.extend_from_slice(&0xffffu16.to_le_bytes());
    } else {
        let chunks = data.chunks(65_535);
        let total_chunks = chunks.len();
        for (idx, chunk) in chunks.enumerate() {
            let bfinal = u8::from(idx + 1 == total_chunks);
            gz.push(bfinal);
            let len = chunk.len() as u16;
            gz.extend_from_slice(&len.to_le_bytes());
            gz.extend_from_slice(&(!len).to_le_bytes());
            gz.extend_from_slice(chunk);
        }
    }
    gz.extend_from_slice(&crc32_ieee(data).to_le_bytes());
    gz.extend_from_slice(&(data.len() as u32).to_le_bytes());
    gz
}

fn wrap_fst_gzip(inner: &[u8], declared_uncomp_len: u64) -> Vec<u8> {
    let gz = encode_gzip_stored(inner);
    let section_len = 16u64 + gz.len() as u64;
    let mut wrapped = Vec::with_capacity(17 + gz.len());
    wrapped.push(254u8); // BlockType::GZipWrapper
    wrapped.extend_from_slice(&section_len.to_be_bytes());
    wrapped.extend_from_slice(&declared_uncomp_len.to_be_bytes());
    wrapped.extend_from_slice(&gz);
    wrapped
}

#[test]
fn regression_issue_a_fst_gzip_wrapper_valid_and_malformed_inner_hierarchy() {
    use svrun_wavedb::WaveDbError;

    let path = TempFstFile::new("svrun_wavedb_gzip_wrapper");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-gzip-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let sig = hdr
            .var(
                "data",
                FstSignalType::bit_vec(8),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(sig, b"00001010").unwrap();
        writer.time_change(15).unwrap();
        writer.signal_change(sig, b"10100101").unwrap();
        writer.finish().unwrap();
    }

    let valid_bytes = std::fs::read(&path).unwrap();
    drop(path);

    // 1. Valid GZipWrapper-wrapped FST parses cleanly with exact values.
    let valid_wrapped = wrap_fst_gzip(&valid_bytes, valid_bytes.len() as u64);
    let db = WaveDb::from_fst_reader(std::io::Cursor::new(&valid_wrapped)).unwrap();
    let id = db.signal_id("top.data").unwrap();
    assert_eq!(db.value_at(id, 0).unwrap().format_bin(), "00001010");
    assert_eq!(db.value_at(id, 15).unwrap().format_bin(), "10100101");

    // 2. Malformed inner Hierarchy::uncomp_len = u64::MAX / 2 inside GZipWrapper
    //    must be rejected with Err(WaveDbError::FstParse(_)) without SIGABRT/OOM/panic.
    let mut corrupt_inner = valid_bytes.clone();
    let mut pos = 0usize;
    let mut patched_hierarchy = false;
    while pos + 9 <= corrupt_inner.len() {
        let block_tpe = corrupt_inner[pos];
        let section_len =
            u64::from_be_bytes(corrupt_inner[pos + 1..pos + 9].try_into().unwrap()) as usize;
        if matches!(block_tpe, 4 | 6 | 7) && pos + 17 <= corrupt_inner.len() {
            corrupt_inner[pos + 9..pos + 17].copy_from_slice(&(u64::MAX / 2).to_be_bytes());
            patched_hierarchy = true;
            break;
        }
        if section_len < 8 {
            break;
        }
        pos = pos.saturating_add(1 + section_len);
    }
    assert!(patched_hierarchy, "expected Hierarchy block in valid FST");

    let corrupt_wrapped = wrap_fst_gzip(&corrupt_inner, corrupt_inner.len() as u64);
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(corrupt_wrapped)).unwrap_err();
    assert!(
        matches!(err, WaveDbError::FstParse(_)),
        "expected FstParse error for corrupt gzip-wrapped hierarchy, got: {err:?}"
    );

    // 3. Nested GZipWrapper (depth > 0) must be rejected cleanly.
    let nested_wrapped = wrap_fst_gzip(&valid_wrapped, valid_wrapped.len() as u64);
    let nested_err = WaveDb::from_fst_reader(std::io::Cursor::new(nested_wrapped)).unwrap_err();
    assert!(
        matches!(nested_err, WaveDbError::FstParse(_)),
        "expected FstParse error for nested gzip wrapper, got: {nested_err:?}"
    );

    // 4. Inflate output exceeding declared uncompress_len must be rejected cleanly.
    let bomb_wrapped = wrap_fst_gzip(&valid_bytes, 32);
    let bomb_err = WaveDb::from_fst_reader(std::io::Cursor::new(bomb_wrapped)).unwrap_err();
    assert!(
        matches!(bomb_err, WaveDbError::FstParse(_)),
        "expected FstParse error for oversized gzip payload, got: {bomb_err:?}"
    );
}

fn encode_gzip_stored_with_fhcrc(data: &[u8]) -> (Vec<u8>, usize) {
    let mut gz = vec![
        0x1f, 0x8b, 8, 0x1e, // FLG = FHCRC | FEXTRA | FNAME | FCOMMENT
        0, 0, 0, 0, 0, 255,
    ];
    gz.extend_from_slice(&2u16.to_le_bytes());
    gz.extend_from_slice(b"SV");
    gz.extend_from_slice(b"wave.fst\0");
    gz.extend_from_slice(b"hdr\0");
    let fhcrc_offset = gz.len();
    let fhcrc = (crc32_ieee(&gz) & 0xffff) as u16;
    gz.extend_from_slice(&fhcrc.to_le_bytes());

    let chunks = data.chunks(65_535);
    let total_chunks = chunks.len();
    for (idx, chunk) in chunks.enumerate() {
        let bfinal = u8::from(idx + 1 == total_chunks);
        gz.push(bfinal);
        let len = chunk.len() as u16;
        gz.extend_from_slice(&len.to_le_bytes());
        gz.extend_from_slice(&(!len).to_le_bytes());
        gz.extend_from_slice(chunk);
    }
    gz.extend_from_slice(&crc32_ieee(data).to_le_bytes());
    gz.extend_from_slice(&(data.len() as u32).to_le_bytes());
    (gz, fhcrc_offset)
}

fn wrap_fst_with_gz(gz: &[u8], declared_uncomp_len: u64) -> Vec<u8> {
    let section_len = 16u64 + gz.len() as u64;
    let mut wrapped = Vec::with_capacity(17 + gz.len());
    wrapped.push(254u8);
    wrapped.extend_from_slice(&section_len.to_be_bytes());
    wrapped.extend_from_slice(&declared_uncomp_len.to_be_bytes());
    wrapped.extend_from_slice(gz);
    wrapped
}

fn make_small_valid_fst() -> Vec<u8> {
    let path = TempFstFile::new("svrun_wavedb_r4_base");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-r4-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let a = hdr
            .var(
                "a",
                FstSignalType::bit_vec(4),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        let b = hdr
            .var(
                "b",
                FstSignalType::bit_vec(4),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        writer.signal_change(a, b"0001").unwrap();
        writer.signal_change(b, b"1010").unwrap();
        writer.time_change(10).unwrap();
        writer.signal_change(a, b"0010").unwrap();
        writer.signal_change(b, b"1100").unwrap();
        writer.finish().unwrap();
    }
    std::fs::read(&path).unwrap()
}

#[test]
fn regression_r3_new_issue_1_rfc1952_crc32_isize_fhcrc_and_wrapper_lengths() {
    use svrun_wavedb::WaveDbError;

    let valid_bytes = make_small_valid_fst();
    let (gz, fhcrc_offset) = encode_gzip_stored_with_fhcrc(&valid_bytes);
    let wrapped = wrap_fst_with_gz(&gz, valid_bytes.len() as u64);

    // Valid FHCRC + CRC32 + ISIZE + lengths passes cleanly.
    let db = WaveDb::from_fst_reader(std::io::Cursor::new(&wrapped)).unwrap();
    assert_eq!(db.signal_count(), 2);

    // 1. Missing 8-byte trailer (both raw truncation and adjusted section_len).
    let truncated = &wrapped[..wrapped.len() - 8];
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(truncated)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    let gz_no_trailer = &gz[..gz.len() - 8];
    let wrapped_no_trailer = wrap_fst_with_gz(gz_no_trailer, valid_bytes.len() as u64);
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(wrapped_no_trailer)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    // 2. Mismatched CRC32 in trailer.
    let mut bad_crc = wrapped.clone();
    let crc_idx = bad_crc.len() - 8;
    bad_crc[crc_idx] ^= 0xff;
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(bad_crc)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    // 3. Mismatched ISIZE in trailer.
    let mut bad_isize = wrapped.clone();
    let isize_idx = bad_isize.len() - 4;
    bad_isize[isize_idx] ^= 0x01;
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(bad_isize)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    // 4. Mismatched FHCRC in header.
    let mut bad_fhcrc = wrapped.clone();
    bad_fhcrc[17 + fhcrc_offset] ^= 0x01;
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(bad_fhcrc)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    // 5. GZipWrapper uncompress_len mismatch (+100).
    let mismatch_uncomp = wrap_fst_with_gz(&gz, valid_bytes.len() as u64 + 100);
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(mismatch_uncomp)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    // 6. GZipWrapper bogus section_len = 16 and oversized section_len.
    let mut bogus_sec16 = wrapped.clone();
    bogus_sec16[1..9].copy_from_slice(&16u64.to_be_bytes());
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(bogus_sec16)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));

    let mut bogus_sec_extra = wrapped;
    bogus_sec_extra.extend_from_slice(&[0u8; 8]);
    let extra_sec_len = (bogus_sec_extra.len() - 1) as u64;
    bogus_sec_extra[1..9].copy_from_slice(&extra_sec_len.to_be_bytes());
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(bogus_sec_extra)).unwrap_err();
    assert!(matches!(err, WaveDbError::FstParse(_)));
}

fn patch_vcdata_chain(fst: &[u8], target_block_tpe: u8, new_chain: &[u8]) -> Vec<u8> {
    let mut pos = 0usize;
    while pos + 9 <= fst.len() {
        let block_tpe = fst[pos];
        let section_start = pos + 1;
        let section_len = u64::from_be_bytes(fst[pos + 1..pos + 9].try_into().unwrap()) as usize;
        if matches!(block_tpe, 1 | 5 | 8) {
            let section_end = section_start + section_len;
            let tt_comp =
                u64::from_be_bytes(fst[section_end - 16..section_end - 8].try_into().unwrap())
                    as usize;
            let time_sec_start = section_end - (tt_comp + 24);
            let chain_len_offset = time_sec_start - 8;
            let old_chain_len = u64::from_be_bytes(
                fst[chain_len_offset..chain_len_offset + 8]
                    .try_into()
                    .unwrap(),
            ) as usize;
            let chain_start = chain_len_offset - old_chain_len;

            let mut out = Vec::new();
            out.extend_from_slice(&fst[..pos]);
            out.push(target_block_tpe);
            let new_section_len = (section_len - old_chain_len + new_chain.len()) as u64;
            out.extend_from_slice(&new_section_len.to_be_bytes());
            out.extend_from_slice(&fst[pos + 9..chain_start]);
            out.extend_from_slice(new_chain);
            out.extend_from_slice(&(new_chain.len() as u64).to_be_bytes());
            out.extend_from_slice(&fst[time_sec_start..]);
            return out;
        }
        pos = section_start + section_len;
    }
    panic!("expected VcData block in FST");
}

#[test]
fn regression_r3_new_issue_2_vcdata_zeros_varint_alias_chain_and_pack_oom_rejected_fast() {
    use std::time::Instant;
    use svrun_wavedb::WaveDbError;

    let valid_bytes = make_small_valid_fst();
    // 10x varint encoding of 0xffff_fffe (zeros = 0x7fff_ffff = 2^31 - 1 per entry).
    let mut poison_chain = Vec::with_capacity(50);
    for _ in 0..10 {
        poison_chain.extend_from_slice(&[0xfe, 0xff, 0xff, 0xff, 0x0f]);
    }

    for &tpe in &[1u8, 5u8, 8u8] {
        let poisoned = patch_vcdata_chain(&valid_bytes, tpe, &poison_chain);
        let start = Instant::now();
        let err = WaveDb::from_fst_reader(std::io::Cursor::new(&poisoned)).unwrap_err();
        let elapsed = start.elapsed();
        assert!(
            matches!(err, WaveDbError::FstParse(_)),
            "block_tpe={tpe} expected FstParse, got {err:?}"
        );
        assert!(
            elapsed.as_secs_f64() < 1.0,
            "block_tpe={tpe} took too long: {elapsed:?}"
        );

        let wrapped = wrap_fst_gzip(&poisoned, poisoned.len() as u64);
        let start_gz = Instant::now();
        let err_gz = WaveDb::from_fst_reader(std::io::Cursor::new(&wrapped)).unwrap_err();
        let elapsed_gz = start_gz.elapsed();
        assert!(
            matches!(err_gz, WaveDbError::FstParse(_)),
            "gzip block_tpe={tpe} expected FstParse, got {err_gz:?}"
        );
        assert!(
            elapsed_gz.as_secs_f64() < 1.0,
            "gzip block_tpe={tpe} took too long: {elapsed_gz:?}"
        );
    }

    // Also test crafted signal-pack uncompressed_length = u32::MAX (0xff,0xff,0xff,0xff,0x0f)
    // inside waves data of a VcData block.
    let path_pack = TempFstFile::new("svrun_wavedb_r4_pack");
    {
        let info = FstInfo {
            start_time: 0,
            timescale_exponent: -9,
            version: "svrun-r4-pack".to_string(),
            date: "2026-11-27".to_string(),
            file_type: FstFileType::Verilog,
        };
        let mut hdr = open_fst(&path_pack, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let bus = hdr
            .var(
                "bus",
                FstSignalType::bit_vec(16),
                FstVarType::Logic,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        for t in 0..20u64 {
            writer.time_change(t * 5).unwrap();
            let val = format!("{t:016b}");
            writer.signal_change(bus, val.as_bytes()).unwrap();
        }
        writer.finish().unwrap();
    }
    let mut pack_oom = std::fs::read(&path_pack).unwrap();
    drop(path_pack);
    let mut pos = 0usize;
    let mut patched_pack = false;
    while pos + 9 <= pack_oom.len() {
        let block_tpe = pack_oom[pos];
        let section_start = pos + 1;
        let section_len =
            u64::from_be_bytes(pack_oom[pos + 1..pos + 9].try_into().unwrap()) as usize;
        if matches!(block_tpe, 1 | 5 | 8) {
            let mut p = section_start + 32;
            let read_v = |buf: &[u8], idx: &mut usize| -> usize {
                let mut acc = 0usize;
                let mut shift = 0usize;
                loop {
                    let b = buf[*idx];
                    *idx += 1;
                    acc |= usize::from(b & 0x7f) << shift;
                    if (b & 0x80) == 0 {
                        return acc;
                    }
                    shift += 7;
                }
            };
            let _frame_uncomp = read_v(&pack_oom, &mut p);
            let frame_comp = read_v(&pack_oom, &mut p);
            let _frame_max_handle = read_v(&pack_oom, &mut p);
            p += frame_comp;
            let _vc_max_handle = read_v(&pack_oom, &mut p);
            // pack_type = '4' (Lz4)
            pack_oom[p] = b'4';
            p += 1;
            // First signal pack chunk starts here; overwrite with 5-byte varint u32::MAX.
            pack_oom[p..p + 5].copy_from_slice(&[0xff, 0xff, 0xff, 0xff, 0x0f]);
            patched_pack = true;
            break;
        }
        pos = section_start + section_len;
    }
    assert!(patched_pack, "expected to patch VcData signal pack header");
    let err_pack = WaveDb::from_fst_reader(std::io::Cursor::new(pack_oom)).unwrap_err();
    assert!(
        matches!(err_pack, WaveDbError::FstParse(ref msg) if msg.contains("uncompressed length exceeds limit")),
        "expected FstParse uncompressed length exceeds limit, got {err_pack:?}"
    );
}

fn push_varint_u64(out: &mut Vec<u8>, mut v: u64) {
    loop {
        let b = (v & 0x7f) as u8;
        v >>= 7;
        if v == 0 {
            out.push(b);
            break;
        }
        out.push(b | 0x80);
    }
}

fn encode_lz4_literals_only(raw: &[u8]) -> Vec<u8> {
    let mut out = Vec::new();
    let len = raw.len();
    if len < 15 {
        out.push((len as u8) << 4);
    } else {
        out.push(0xf0);
        let mut rem = len - 15;
        while rem >= 255 {
            out.push(255);
            rem -= 255;
        }
        out.push(rem as u8);
    }
    out.extend_from_slice(raw);
    out
}

fn make_n_signal_fst(num_signals: usize, width: u32) -> Vec<u8> {
    let path = TempFstFile::new(&format!("svrun_wavedb_r5_{num_signals}_{width}"));
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-r5-test".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let mut handles = Vec::with_capacity(num_signals);
        for i in 0..num_signals {
            let h = hdr
                .var(
                    format!("s{i}"),
                    FstSignalType::bit_vec(width),
                    FstVarType::Wire,
                    FstVarDirection::Implicit,
                    None,
                )
                .unwrap();
            handles.push(h);
        }
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        writer.time_change(0).unwrap();
        let val0 = "0".repeat(width as usize);
        for &h in &handles {
            writer.signal_change(h, val0.as_bytes()).unwrap();
        }
        writer.time_change(10).unwrap();
        let prefix = "0".repeat(width.saturating_sub(16) as usize);
        for (i, &h) in handles.iter().enumerate() {
            let val1 = format!("{prefix}{:016b}", (i + 1) as u16);
            writer
                .signal_change(h, &val1.as_bytes()[val1.len() - width as usize..])
                .unwrap();
        }
        writer.finish().unwrap();
    }
    std::fs::read(&path).unwrap()
}

fn patch_vcdata_cumulative_packs(
    fst: &[u8],
    target_block_tpe: u8,
    num_signals: usize,
    uncomp_per_signal: u64,
) -> Vec<u8> {
    let mut pos = 0usize;
    while pos + 9 <= fst.len() {
        let block_tpe = fst[pos];
        let section_start = pos + 1;
        let section_len = u64::from_be_bytes(fst[pos + 1..pos + 9].try_into().unwrap()) as usize;
        if matches!(block_tpe, 1 | 5 | 8) {
            let section_end = section_start + section_len;
            let tt_comp =
                u64::from_be_bytes(fst[section_end - 16..section_end - 8].try_into().unwrap())
                    as usize;
            let time_sec_start = section_end - (tt_comp + 24);

            let read_v = |buf: &[u8], idx: &mut usize| -> usize {
                let mut acc = 0usize;
                let mut shift = 0usize;
                loop {
                    let b = buf[*idx];
                    *idx += 1;
                    acc |= usize::from(b & 0x7f) << shift;
                    if (b & 0x80) == 0 {
                        return acc;
                    }
                    shift += 7;
                }
            };

            let mut p = section_start + 32;
            let _frame_uncomp = read_v(fst, &mut p);
            let frame_comp = read_v(fst, &mut p);
            let _frame_max_handle = read_v(fst, &mut p);
            p += frame_comp;
            let _vc_max_handle = read_v(fst, &mut p);
            let vc_data_start = p;

            let mut chunk = Vec::new();
            push_varint_u64(&mut chunk, uncomp_per_signal);
            chunk.extend_from_slice(&[0u8; 4]);
            let chunk_len = chunk.len() as u64;

            let mut waves = Vec::with_capacity(num_signals * chunk.len());
            let mut chain = Vec::with_capacity(num_signals * 2);
            for i in 0..num_signals {
                waves.extend_from_slice(&chunk);
                let delta = if i == 0 { 1u64 } else { chunk_len };
                push_varint_u64(&mut chain, (delta << 1) | 1);
            }

            let mut body = Vec::new();
            body.extend_from_slice(&fst[section_start + 8..vc_data_start]);
            body.push(b'4'); // LZ4 signal pack
            body.extend_from_slice(&waves);
            body.extend_from_slice(&chain);
            body.extend_from_slice(&(chain.len() as u64).to_be_bytes());
            body.extend_from_slice(&fst[time_sec_start..section_end]);

            let mut out = Vec::new();
            out.extend_from_slice(&fst[..pos]);
            out.push(target_block_tpe);
            out.extend_from_slice(&((8 + body.len()) as u64).to_be_bytes());
            out.extend_from_slice(&body);
            out.extend_from_slice(&fst[section_end..]);
            return out;
        }
        pos = section_start + section_len;
    }
    panic!("expected VcData block in FST");
}

#[test]
fn regression_r4_x1b_cumulative_vcdata_signal_pack_bomb_rejected_fast() {
    use std::time::Instant;
    use svrun_wavedb::WaveDbError;

    let base_fst = make_n_signal_fst(16, 65_536);
    let sixty_four_mib = 64 * 1024 * 1024;

    for &tpe in &[1u8, 5u8, 8u8] {
        let bomb = patch_vcdata_cumulative_packs(&base_fst, tpe, 16, sixty_four_mib);
        let start = Instant::now();
        let err = WaveDb::from_fst_reader(std::io::Cursor::new(&bomb)).unwrap_err();
        let elapsed = start.elapsed();
        assert!(
            matches!(err, WaveDbError::FstParse(ref msg) if msg.contains("cumulative signal pack uncompressed length exceeds limit")),
            "block_tpe={tpe} expected cumulative FstParse error, got {err:?}"
        );
        assert!(
            elapsed.as_secs_f64() < 0.01,
            "block_tpe={tpe} took too long: {elapsed:?}"
        );

        let wrapped = wrap_fst_gzip(&bomb, bomb.len() as u64);
        let start_gz = Instant::now();
        let err_gz = WaveDb::from_fst_reader(std::io::Cursor::new(&wrapped)).unwrap_err();
        let elapsed_gz = start_gz.elapsed();
        assert!(
            matches!(err_gz, WaveDbError::FstParse(ref msg) if msg.contains("cumulative signal pack uncompressed length exceeds limit")),
            "gzip block_tpe={tpe} expected cumulative FstParse error, got {err_gz:?}"
        );
        assert!(
            elapsed_gz.as_secs_f64() < 0.1,
            "gzip block_tpe={tpe} took too long: {elapsed_gz:?}"
        );
    }
}

fn replace_hierarchy_and_geometry(fst: &[u8], num_vars: usize, var_width: u32) -> Vec<u8> {
    // Build raw Hierarchy bytes: Scope(top) + N x Logic var(width) + UpScope
    let mut hier_raw = Vec::new();
    hier_raw.push(254); // Scope
    hier_raw.push(0); // Module
    hier_raw.extend_from_slice(b"top\0");
    hier_raw.extend_from_slice(b"top_mod\0");
    for i in 0..num_vars {
        hier_raw.push(23); // FstVarType::Logic
        hier_raw.push(0); // Implicit
        hier_raw.extend_from_slice(format!("v{i}\0").as_bytes());
        push_varint_u64(&mut hier_raw, u64::from(var_width));
        push_varint_u64(&mut hier_raw, 0); // not alias
    }
    hier_raw.push(255); // UpScope
    let hier_comp = encode_lz4_literals_only(&hier_raw);

    // Build Geometry bytes (uncompressed)
    let mut geom_raw = Vec::new();
    for _ in 0..num_vars {
        push_varint_u64(&mut geom_raw, u64::from(var_width));
    }

    // Reassemble FST keeping Header (patched counts) and VcData from `fst`,
    // replacing Geometry (3) and Hierarchy (4|6|7).
    let mut out = Vec::new();
    let mut pos = 0usize;
    let mut wrote_hier = false;
    let mut wrote_geom = false;
    while pos + 9 <= fst.len() {
        let block_tpe = fst[pos];
        let section_start = pos + 1;
        let section_len = u64::from_be_bytes(fst[pos + 1..pos + 9].try_into().unwrap()) as usize;
        let section_end = section_start + section_len;
        match block_tpe {
            0 => {
                // Header: copy and patch var_cnt (offset 49..57) and max_handle (offset 57..65)
                let mut hdr = fst[pos..section_end].to_vec();
                hdr[49..57].copy_from_slice(&(num_vars as u64).to_be_bytes());
                hdr[57..65].copy_from_slice(&(num_vars as u64).to_be_bytes());
                out.extend_from_slice(&hdr);
            }
            4 | 6 | 7 => {
                if !wrote_hier {
                    out.push(6); // HierarchyLZ4
                    let sec_len = (16 + hier_comp.len()) as u64;
                    out.extend_from_slice(&sec_len.to_be_bytes());
                    out.extend_from_slice(&(hier_raw.len() as u64).to_be_bytes());
                    out.extend_from_slice(&hier_comp);
                    wrote_hier = true;
                }
            }
            3 => {
                if !wrote_geom {
                    out.push(3); // Geometry
                    let sec_len = (24 + geom_raw.len()) as u64;
                    out.extend_from_slice(&sec_len.to_be_bytes());
                    out.extend_from_slice(&(geom_raw.len() as u64).to_be_bytes());
                    out.extend_from_slice(&(num_vars as u64).to_be_bytes());
                    out.extend_from_slice(&geom_raw);
                    wrote_geom = true;
                }
            }
            _ => {
                out.extend_from_slice(&fst[pos..section_end]);
            }
        }
        pos = section_end;
    }
    assert!(wrote_hier && wrote_geom);
    out
}

#[test]
fn regression_r4_x2b_extreme_var_width_and_cumulative_init_rejected_fast() {
    use std::time::Instant;
    use svrun_wavedb::{WaveDbError, MAX_SIGNAL_WIDTH};

    let base_fst = make_n_signal_fst(4, 1);

    // Case A (X2b): 4x 1_000_000_000-bit Logic vars -> immediate FstParse in < 10ms, zero OOM
    let x2b_fst = replace_hierarchy_and_geometry(&base_fst, 4, 1_000_000_000);
    let start = Instant::now();
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(&x2b_fst)).unwrap_err();
    let elapsed = start.elapsed();
    assert!(
        matches!(err, WaveDbError::FstParse(ref msg) if msg.contains("exceeds maximum supported width")),
        "expected FstParse max width error, got {err:?}"
    );
    assert!(
        elapsed.as_secs_f64() < 0.01,
        "X2b rejection took too long: {elapsed:?}"
    );

    // Case B: 65x MAX_SIGNAL_WIDTH (16_777_216 bits = 4 MiB init each -> 260 MiB > 256 MiB)
    let cum_fst = replace_hierarchy_and_geometry(&base_fst, 65, MAX_SIGNAL_WIDTH);
    let start_cum = Instant::now();
    let err_cum = WaveDb::from_fst_reader(std::io::Cursor::new(&cum_fst)).unwrap_err();
    let elapsed_cum = start_cum.elapsed();
    assert!(
        matches!(err_cum, WaveDbError::FstParse(ref msg) if msg.contains("cumulative signal initial-state allocation exceeds")),
        "expected FstParse cumulative init error, got {err_cum:?}"
    );
    assert!(
        elapsed_cum.as_secs_f64() < 2.0,
        "X2b cumulative rejection took too long: {elapsed_cum:?}"
    );
}

fn repeat_vcdata_sections_with_tt(
    fst: &[u8],
    repeat_count: usize,
    uncomp_per_signal: u64,
    override_tt: Option<(u64, u64)>,
) -> Vec<u8> {
    let mut out = Vec::new();
    let mut vc_section: Option<Vec<u8>> = None;
    let mut pos = 0usize;
    while pos + 9 <= fst.len() {
        let block_tpe = fst[pos];
        let section_start = pos + 1;
        let section_len = u64::from_be_bytes(fst[pos + 1..pos + 9].try_into().unwrap()) as usize;
        let section_end = section_start + section_len;
        if matches!(block_tpe, 1 | 5 | 8) {
            if vc_section.is_none() {
                let mut single = if uncomp_per_signal > 0 {
                    patch_vcdata_cumulative_packs(
                        &fst[pos..section_end],
                        block_tpe,
                        1,
                        uncomp_per_signal,
                    )
                } else {
                    fst[pos..section_end].to_vec()
                };
                if let Some((tt_uncomp, tt_items)) = override_tt {
                    let slen = single.len();
                    single[slen - 24..slen - 16].copy_from_slice(&tt_uncomp.to_be_bytes());
                    single[slen - 8..slen].copy_from_slice(&tt_items.to_be_bytes());
                }
                vc_section = Some(single);
            }
            if let Some(ref sec) = vc_section {
                for _ in 0..repeat_count {
                    out.extend_from_slice(sec);
                }
            }
        } else {
            out.extend_from_slice(&fst[pos..section_end]);
        }
        pos = section_end;
    }
    assert!(vc_section.is_some(), "expected VcData section");
    out
}

#[test]
fn regression_r6_vector_b_multi_section_vcdata_time_table_and_blackout_rejected_fast() {
    use std::time::Instant;
    use svrun_wavedb::WaveDbError;

    let base_fst = make_n_signal_fst(1, 1);

    // 1. Vector B: 16 VcData sections x 32 MiB `mu` each (512 MiB cumulative > 256 MiB MAX_FST_ALLOC)
    //    must be rejected immediately during stream validation without decompressing/allocating 512 MiB.
    let multi_vc = repeat_vcdata_sections_with_tt(&base_fst, 16, 32 * 1024 * 1024, None);
    let start = Instant::now();
    let err = WaveDb::from_fst_reader(std::io::Cursor::new(&multi_vc)).unwrap_err();
    let elapsed = start.elapsed();
    assert!(
        matches!(err, WaveDbError::FstParse(ref msg) if msg.contains("cumulative signal pack uncompressed length exceeds limit")),
        "expected FstParse cumulative vcdata error, got {err:?}"
    );
    assert!(
        elapsed.as_secs_f64() < 0.1,
        "Vector B rejection took too long: {elapsed:?}"
    );

    // Also verify GZipWrapper around multi-section Vector B is rejected fast.
    let multi_vc_gz = wrap_fst_gzip(&multi_vc, multi_vc.len() as u64);
    let err_gz = WaveDb::from_fst_reader(std::io::Cursor::new(&multi_vc_gz)).unwrap_err();
    assert!(
        matches!(err_gz, WaveDbError::FstParse(ref msg) if msg.contains("cumulative signal pack uncompressed length exceeds limit")),
        "expected gzipped Vector B FstParse error, got {err_gz:?}"
    );

    // 2. Single-section time_table `tt_items * 8 > MAX_FST_ALLOC` (35M items = 280 MB > 256 MiB)
    //    must be rejected even though `tt_items <= MAX_FST_ALLOC`.
    let single_tt_bomb =
        repeat_vcdata_sections_with_tt(&base_fst, 1, 0, Some((40_000_000, 35_000_000)));
    let err_tt_single = WaveDb::from_fst_reader(std::io::Cursor::new(&single_tt_bomb)).unwrap_err();
    assert!(
        matches!(err_tt_single, WaveDbError::FstParse(ref msg) if msg.contains("time table metadata")),
        "expected FstParse single-section time_table error, got {err_tt_single:?}"
    );

    // 3. Cumulative multi-section time_table (`4` sections x `10M` items x 8B = 320 MB > 256 MiB).
    let cum_tt_bomb =
        repeat_vcdata_sections_with_tt(&base_fst, 4, 0, Some((12_000_000, 10_000_000)));
    let err_tt_cum = WaveDb::from_fst_reader(std::io::Cursor::new(&cum_tt_bomb)).unwrap_err();
    assert!(
        matches!(err_tt_cum, WaveDbError::FstParse(ref msg) if msg.contains("cumulative time table allocation exceeds limit")),
        "expected FstParse cumulative time_table error, got {err_tt_cum:?}"
    );

    // 4. Blackout `num_blackouts * 16 > MAX_FST_ALLOC` rejected cleanly.
    let mut blackout_fst = base_fst;
    let num_blackouts = 16_777_217u64;
    let mut bo_varint = Vec::new();
    push_varint_u64(&mut bo_varint, num_blackouts);
    let bo_sec_len = num_blackouts + 8;
    blackout_fst.push(2u8); // Blackout
    blackout_fst.extend_from_slice(&bo_sec_len.to_be_bytes());
    blackout_fst.extend_from_slice(&bo_varint);
    blackout_fst.resize(
        blackout_fst.len() + (bo_sec_len as usize - 8 - bo_varint.len()),
        0,
    );
    let err_bo = WaveDb::from_fst_reader(std::io::Cursor::new(&blackout_fst)).unwrap_err();
    assert!(
        matches!(err_bo, WaveDbError::FstParse(ref msg) if msg.contains("blackout")),
        "expected FstParse blackout error, got {err_bo:?}"
    );
}

#[test]
fn regression_r6_vector_c_1bit_4m_transitions_alias_and_string_bounds() {
    use std::time::Instant;
    use svrun_wavedb::{WaveDbError, WaveDbLimits};

    // 1. Vector C: Single-section 1-bit FST with 4,000,000 transitions must fail cleanly with
    //    WaveDbError::FstParse under default 256 MiB MAX_TOTAL_SAMPLE_BYTES instead of ~573 MiB RSS.
    let path_c = TempFstFile::new("svrun_wavedb_r6_vector_c");
    let info = FstInfo {
        start_time: 0,
        timescale_exponent: -9,
        version: "svrun-r6-vec-c".to_string(),
        date: "2026-11-27".to_string(),
        file_type: FstFileType::Verilog,
    };
    {
        let mut hdr = open_fst(&path_c, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let bit_h = hdr
            .var(
                "clk",
                FstSignalType::bit_vec(1),
                FstVarType::Wire,
                FstVarDirection::Input,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        for t in 0..4_000_000u64 {
            writer.time_change(t).unwrap();
            let val = if t % 2 == 0 { b"0" } else { b"1" };
            writer.signal_change(bit_h, val).unwrap();
        }
        writer.finish().unwrap();
    }

    let start_c = Instant::now();
    let err_c = WaveDb::from_fst_file(&path_c).unwrap_err();
    let elapsed_c = start_c.elapsed();
    drop(path_c);
    assert!(
        matches!(err_c, WaveDbError::FstParse(ref msg) if msg.contains("sample storage")),
        "expected FstParse sample budget error for Vector C, got {err_c:?}"
    );
    assert!(
        elapsed_c.as_secs_f64() < 10.0,
        "Vector C rejection took too long: {elapsed_c:?}"
    );

    // 2. FST `is_alias` handle amplification & GenericString sample bytes via from_fst_file_with_limits.
    let path_alias = TempFstFile::new("svrun_wavedb_r6_alias_str");
    {
        let mut hdr = open_fst(&path_alias, &info).unwrap();
        hdr.scope("top", "top_mod", FstScopeType::Module).unwrap();
        let primary_h = hdr
            .var(
                "primary",
                FstSignalType::bit_vec(1),
                FstVarType::Wire,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        for i in 0..64 {
            let _ = hdr
                .var(
                    format!("alias_{i}"),
                    FstSignalType::bit_vec(1),
                    FstVarType::Wire,
                    FstVarDirection::Implicit,
                    Some(primary_h),
                )
                .unwrap();
        }
        let str_h = hdr
            .var(
                "msg",
                FstSignalType::bit_vec(512),
                FstVarType::GenericString,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut writer = hdr.finish().unwrap();
        let msg_a = "0".repeat(512);
        let msg_b = "1".repeat(512);
        for t in 0..20u64 {
            writer.time_change(t).unwrap();
            writer
                .signal_change(primary_h, if t % 2 == 0 { b"0" } else { b"1" })
                .unwrap();
            writer
                .signal_change(
                    str_h,
                    if t % 2 == 0 {
                        msg_a.as_bytes()
                    } else {
                        msg_b.as_bytes()
                    },
                )
                .unwrap();
        }
        writer.finish().unwrap();
    }

    // Tight max_init_bytes catches 66 variables' metadata allocation in read_hierarchy.
    let err_hier_meta = WaveDb::from_fst_file_with_limits(
        &path_alias,
        WaveDbLimits {
            max_init_bytes: 2048,
            ..WaveDbLimits::default()
        },
    )
    .unwrap_err();
    assert!(
        matches!(err_hier_meta, WaveDbError::FstParse(ref msg) if msg.contains("metadata allocation")),
        "expected FstParse metadata error for alias hierarchy, got {err_hier_meta:?}"
    );

    // Tight max_sample_bytes catches alias multiplication + GenericString samples in read_signals.
    let err_alias_samples = WaveDb::from_fst_file_with_limits(
        &path_alias,
        WaveDbLimits {
            max_sample_bytes: 8192,
            ..WaveDbLimits::default()
        },
    )
    .unwrap_err();
    assert!(
        matches!(err_alias_samples, WaveDbError::FstParse(ref msg) if msg.contains("sample storage")),
        "expected FstParse sample error for alias+string FST, got {err_alias_samples:?}"
    );

    // Default limits load the alias+string FST cleanly.
    let ok_db = WaveDb::from_fst_file(&path_alias).unwrap();
    assert_eq!(ok_db.signal_count(), 66);
    assert!(ok_db.total_sample_bytes() > 8192);
}

#[test]
fn t5_bug3_fst_byte_signed_and_diff_traces_int_equiv() {
    use svrun_wavedb::PortMapping;

    let path_ref = TempFstFile::new("t5_bug3_ref_byte.fst");
    let path_dut = TempFstFile::new("t5_bug3_dut_int.fst");

    {
        let info = FstInfo {
            start_time: 0,
            timescale_exponent: -9,
            version: "t5_bug3_ref".to_string(),
            date: String::new(),
            file_type: FstFileType::Verilog,
        };
        let mut hdr = open_fst(&path_ref, &info).unwrap();
        hdr.scope("sc", "sc_mod", FstScopeType::Module).unwrap();
        let val = hdr
            .var(
                "val",
                FstSignalType::bit_vec(8),
                FstVarType::Byte,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut w = hdr.finish().unwrap();
        w.time_change(0).unwrap();
        w.signal_change(val, b"11111111").unwrap();
        w.time_change(10).unwrap();
        w.finish().unwrap();
    }

    {
        let info = FstInfo {
            start_time: 0,
            timescale_exponent: -9,
            version: "t5_bug3_dut".to_string(),
            date: String::new(),
            file_type: FstFileType::Verilog,
        };
        let mut hdr = open_fst(&path_dut, &info).unwrap();
        hdr.scope("dut", "dut_mod", FstScopeType::Module).unwrap();
        let val = hdr
            .var(
                "val",
                FstSignalType::bit_vec(32),
                FstVarType::Int,
                FstVarDirection::Implicit,
                None,
            )
            .unwrap();
        hdr.up_scope().unwrap();
        let mut w = hdr.finish().unwrap();
        w.time_change(0).unwrap();
        w.signal_change(val, b"11111111111111111111111111111111")
            .unwrap();
        w.time_change(10).unwrap();
        w.finish().unwrap();
    }

    let ref_db = WaveDb::from_fst_file(&path_ref).unwrap();
    let dut_db = WaveDb::from_fst_file(&path_dut).unwrap();

    let byte_meta = ref_db
        .signal_meta(ref_db.signal_id("sc.val").unwrap())
        .unwrap();
    assert!(byte_meta.signed, "FST Byte variable must be signed");
    assert!(!byte_meta.four_state, "FST Byte variable must be 2-state");

    let mapping = TraceMapping {
        ports: vec![PortMapping {
            ref_signal: "sc.val".to_string(),
            dut_signal: "dut.val".to_string(),
            is_two_state_ref: true,
            ignore_x_on_ref: false,
        }],
        auto_match_by_name: false,
        t_start: 0,
        t_end: Some(10),
        ..TraceMapping::default()
    };
    let pkt = diff_traces(&ref_db, &dut_db, &mapping);
    let EvidencePayload::DiffTraces(dp) = &pkt.payload else {
        panic!("expected DiffTraces");
    };
    assert!(dp.equivalent, "8-bit -1 and 32-bit -1 must be equivalent");
    assert_eq!(dp.t_div, None);
    assert_eq!(dp.divergences, []);
}
