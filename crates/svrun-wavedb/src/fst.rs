//! Feature-gated Fast Signal Trace (FST) waveform reader (`--features fst`).

use std::any::Any;
use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::fs::File;
use std::io::{BufRead, BufReader, Cursor, Read, Seek, SeekFrom};
use std::panic::{self, AssertUnwindSafe};
use std::path::Path;

use fst_reader::{
    FstFilter, FstHierarchyEntry, FstReader, FstSignalValue, FstVarType, ReadSignalsError,
    ReaderError,
};

use crate::error::{WaveDbError, WaveDbResult};
use crate::model::{SourceLoc, WaveDb, WaveDbLimits, WaveSignalId, WaveSignalSpec, WaveVarKind};
use crate::value::WaveValue;

impl WaveDb {
    /// Reads and parses an FST waveform file from disk into a [`WaveDb`] using explicit
    /// [`WaveDbLimits`].
    pub fn from_fst_file_with_limits(
        path: impl AsRef<Path>,
        limits: WaveDbLimits,
    ) -> WaveDbResult<Self> {
        let file = File::open(path.as_ref())?;
        Self::from_fst_reader_with_limits(BufReader::new(file), limits)
    }

    /// Reads and parses an FST waveform file from disk into a [`WaveDb`].
    pub fn from_fst_file(path: impl AsRef<Path>) -> WaveDbResult<Self> {
        Self::from_fst_file_with_limits(path, WaveDbLimits::default())
    }

    /// Parses an FST stream from any buffered, seekable reader into a [`WaveDb`] using explicit
    /// [`WaveDbLimits`].
    pub fn from_fst_reader_with_limits<R: BufRead + Seek>(
        mut reader: R,
        limits: WaveDbLimits,
    ) -> WaveDbResult<Self> {
        match validate_and_prepare_fst(&mut reader)? {
            PreparedFst::Original => Self::load_from_validated_fst_reader(reader, limits),
            PreparedFst::Inflated(cursor) => Self::load_from_validated_fst_reader(cursor, limits),
        }
    }

    /// Parses an FST stream from any buffered, seekable reader into a [`WaveDb`].
    pub fn from_fst_reader<R: BufRead + Seek>(reader: R) -> WaveDbResult<Self> {
        Self::from_fst_reader_with_limits(reader, WaveDbLimits::default())
    }

    fn load_from_validated_fst_reader<R: BufRead + Seek>(
        reader: R,
        limits: WaveDbLimits,
    ) -> WaveDbResult<Self> {
        let mut fst = panic::catch_unwind(AssertUnwindSafe(|| {
            FstReader::open_and_read_time_table(reader)
        }))
        .map_err(|payload| {
            WaveDbError::FstParse(format!(
                "corrupt FST header/time table: {}",
                panic_payload_msg(payload.as_ref())
            ))
        })?
        .map_err(map_reader_err)?;

        let header =
            panic::catch_unwind(AssertUnwindSafe(|| fst.get_header())).map_err(|payload| {
                WaveDbError::FstParse(format!(
                    "corrupt FST header: {}",
                    panic_payload_msg(payload.as_ref())
                ))
            })?;

        let mut db = Self::new().with_limits(limits);
        db.set_timescale_exponent(header.timescale_exponent);
        db.set_end_time(header.end_time);
        if !header.version.is_empty() {
            db.set_version(header.version);
        }
        if !header.date.is_empty() {
            db.set_date(header.date);
        }

        let mut scope_stack: Vec<String> = Vec::new();
        let mut path_id_to_file: BTreeMap<u64, u32> = BTreeMap::new();
        let mut pending_loc: Option<SourceLoc> = None;
        let mut handle_to_signals: BTreeMap<usize, Vec<(WaveSignalId, u32, WaveVarKind)>> =
            BTreeMap::new();
        let mut hier_err: Option<WaveDbError> = None;
        let mut var_decl_bytes = 0u64;

        panic::catch_unwind(AssertUnwindSafe(|| {
            fst.read_hierarchy(|entry| {
                if hier_err.is_some() {
                    return;
                }
                match entry {
                    FstHierarchyEntry::Scope { name, .. } => {
                        scope_stack.push(name);
                        pending_loc = None;
                    }
                    FstHierarchyEntry::UpScope => {
                        scope_stack.pop();
                        pending_loc = None;
                    }
                    FstHierarchyEntry::PathName { id, name } => {
                        let file_id = db.add_file(name);
                        path_id_to_file.insert(id, file_id);
                    }
                    FstHierarchyEntry::SourceStem {
                        is_instantiation: false,
                        path_id,
                        line,
                    } => {
                        if let Some(&file_id) = path_id_to_file.get(&path_id) {
                            pending_loc = Some(SourceLoc {
                                file: file_id,
                                line: line as u32,
                                column: 0,
                                expansion: None,
                            });
                        }
                    }
                    FstHierarchyEntry::Var {
                        tpe,
                        name,
                        length,
                        handle,
                        ..
                    } => {
                        let canonical_name = normalize_fst_var_name(&name);
                        let full_path = if scope_stack.is_empty() {
                            canonical_name.clone()
                        } else {
                            format!("{}.{canonical_name}", scope_stack.join("."))
                        };
                        let (kind, four_state, is_net, signed) = classify_fst_var(tpe);
                        let width = match kind {
                            WaveVarKind::Real => 64,
                            WaveVarKind::String | WaveVarKind::Event | WaveVarKind::Logic => {
                                length.max(1)
                            }
                        };
                        if width > limits.max_signal_width {
                            hier_err = Some(WaveDbError::FstParse(format!(
                                "FST variable '{full_path}' width {width} exceeds maximum supported width {}",
                                limits.max_signal_width
                            )));
                            return;
                        }
                        var_decl_bytes = var_decl_bytes.saturating_add(64);
                        if var_decl_bytes > limits.max_init_bytes {
                            hier_err = Some(WaveDbError::FstParse(format!(
                                "FST cumulative signal metadata allocation exceeds {} bytes",
                                limits.max_init_bytes
                            )));
                            return;
                        }
                        if let Err(err) = db.ensure_signal_budget(&full_path, width) {
                            hier_err = Some(map_fst_signal_err(err));
                            return;
                        }
                        let init = if four_state {
                            WaveValue::all_x(width, signed)
                        } else {
                            WaveValue::zero(width, signed)
                        };
                        let spec = WaveSignalSpec {
                            full_path,
                            width,
                            signed,
                            four_state,
                            is_net,
                            kind,
                            decl_loc: pending_loc.take(),
                            init,
                        };
                        match db.add_signal(spec) {
                            Ok(sig_id) => {
                                if let Some((base, suffix)) = canonical_name.split_once('[') {
                                    if !base.is_empty() && suffix.ends_with(']') {
                                        let alias = if scope_stack.is_empty() {
                                            base.to_string()
                                        } else {
                                            format!("{}.{base}", scope_stack.join("."))
                                        };
                                        db.register_lookup_alias(alias, sig_id);
                                    }
                                }
                                let h_idx = handle.get_index();
                                handle_to_signals
                                    .entry(h_idx)
                                    .or_default()
                                    .push((sig_id, width, kind));
                            }
                            Err(e) => {
                                hier_err = Some(map_fst_signal_err(e));
                            }
                        }
                    }
                    _ => {}
                }
            })
        }))
        .map_err(|payload| {
            WaveDbError::FstParse(format!(
                "corrupt FST hierarchy: {}",
                panic_payload_msg(payload.as_ref())
            ))
        })?
        .map_err(map_reader_err)?;

        if let Some(e) = hier_err {
            return Err(e);
        }

        let mut per_sig_last_time: Vec<Option<(u64, u32)>> = vec![None; db.signal_count()];
        panic::catch_unwind(AssertUnwindSafe(|| {
            fst.read_signals(&FstFilter::all(), |time, handle, val| -> WaveDbResult<()> {
                let Some(targets) = handle_to_signals.get(&handle.get_index()) else {
                    return Ok(());
                };
                match val {
                    FstSignalValue::Real(r) => {
                        let wval = WaveValue::from_u64(64, false, r.to_bits());
                        for &(sig_id, _, _) in targets {
                            let delta = next_fst_delta(&mut per_sig_last_time, sig_id, time);
                            db.ensure_sample_budget(sig_id, time, delta, 0)
                                .map_err(map_fst_budget_err)?;
                            db.record_sample(sig_id, time, delta, wval.clone())
                                .map_err(map_fst_budget_err)?;
                        }
                    }
                    FstSignalValue::String(bytes) => {
                        let text = String::from_utf8_lossy(bytes);
                        for &(sig_id, width, kind) in targets {
                            let delta = next_fst_delta(&mut per_sig_last_time, sig_id, time);
                            if kind == WaveVarKind::String {
                                db.ensure_sample_budget(sig_id, time, delta, text.len())
                                    .map_err(map_fst_budget_err)?;
                                db.record_string_sample(sig_id, time, delta, text.to_string())
                                    .map_err(map_fst_budget_err)?;
                            } else {
                                db.ensure_sample_budget(sig_id, time, delta, 0)
                                    .map_err(map_fst_budget_err)?;
                                let wval = WaveValue::from_vcd_bits(width, &text);
                                db.record_sample(sig_id, time, delta, wval)
                                    .map_err(map_fst_budget_err)?;
                            }
                        }
                    }
                }
                Ok(())
            })
        }))
        .map_err(|payload| {
            WaveDbError::FstParse(format!(
                "corrupt FST signal block: {}",
                panic_payload_msg(payload.as_ref())
            ))
        })?
        .map_err(|err| match err {
            ReadSignalsError::ReadError(r) => map_reader_err(r),
            ReadSignalsError::CallbackError(e) => e,
        })?;

        Ok(db)
    }
}

fn map_fst_signal_err(err: WaveDbError) -> WaveDbError {
    match err {
        WaveDbError::MemoryBudgetExceeded { message, .. } => {
            WaveDbError::FstParse(format!("FST cumulative {message}"))
        }
        other => other,
    }
}

fn map_fst_budget_err(err: WaveDbError) -> WaveDbError {
    match err {
        WaveDbError::MemoryBudgetExceeded { message, .. } => WaveDbError::FstParse(message),
        other => other,
    }
}

fn normalize_fst_var_name(name: &str) -> String {
    if let Some((base, rest)) = name.split_once(" [") {
        let compact_rest: String = rest.split_whitespace().collect();
        if !base.is_empty() && compact_rest.ends_with(']') {
            return format!("{base}[{compact_rest}");
        }
    }
    name.to_string()
}

fn panic_payload_msg(payload: &(dyn Any + Send)) -> String {
    if let Some(s) = payload.downcast_ref::<&'static str>() {
        (*s).to_string()
    } else if let Some(s) = payload.downcast_ref::<String>() {
        s.clone()
    } else {
        "internal fst-reader panic".to_string()
    }
}

fn next_fst_delta(
    per_sig_last_time: &mut [Option<(u64, u32)>],
    sig_id: WaveSignalId,
    time: u64,
) -> u32 {
    let slot = &mut per_sig_last_time[sig_id.0 as usize];
    let delta = match *slot {
        Some((prev_t, prev_d)) if prev_t == time => prev_d.saturating_add(1),
        _ => 0,
    };
    *slot = Some((time, delta));
    delta
}

fn classify_fst_var(tpe: FstVarType) -> (WaveVarKind, bool, bool, bool) {
    if tpe.is_real() {
        return (WaveVarKind::Real, false, false, false);
    }
    match tpe {
        FstVarType::GenericString => (WaveVarKind::String, false, false, false),
        FstVarType::Event => (WaveVarKind::Event, false, false, false),
        FstVarType::Bit => (WaveVarKind::Logic, false, false, false),
        FstVarType::Byte | FstVarType::Int | FstVarType::ShortInt | FstVarType::LongInt => {
            (WaveVarKind::Logic, false, false, true)
        }
        FstVarType::Wire
        | FstVarType::Tri
        | FstVarType::Tri0
        | FstVarType::Tri1
        | FstVarType::Wand
        | FstVarType::Wor
        | FstVarType::Supply0
        | FstVarType::Supply1
        | FstVarType::TriReg
        | FstVarType::TriAnd
        | FstVarType::TriOr => (WaveVarKind::Logic, true, true, false),
        FstVarType::Integer => (WaveVarKind::Logic, true, false, true),
        _ => (WaveVarKind::Logic, true, false, false),
    }
}

fn map_reader_err(err: ReaderError) -> WaveDbError {
    match err {
        ReaderError::Io(io_err) => WaveDbError::Io(io_err),
        other => WaveDbError::FstParse(other.to_string()),
    }
}

const MAX_FST_ALLOC: u64 = 256 * 1024 * 1024;
const MAX_FST_HANDLES: u64 = 16_777_216;
const HEADER_LENGTH: u64 = 329;

enum PreparedFst {
    Original,
    Inflated(Cursor<Vec<u8>>),
}

fn validate_and_prepare_fst<R: Read + Seek>(reader: &mut R) -> WaveDbResult<PreparedFst> {
    let file_len = reader.seek(SeekFrom::End(0))?;
    if file_len == 0 {
        return Err(WaveDbError::FstParse("empty FST stream".to_string()));
    }
    reader.seek(SeekFrom::Start(0))?;

    let first_block = read_u8_checked(reader)?;
    if first_block == 254 {
        let section_start = reader.stream_position()?;
        let section_len = read_u64_be(reader)?;
        let uncompress_len = read_u64_be(reader)?;
        if section_len < 16
            || section_start
                .checked_add(section_len)
                .is_none_or(|end| end > file_len)
            || uncompress_len == 0
            || uncompress_len > MAX_FST_ALLOC
        {
            return Err(WaveDbError::FstParse(
                "invalid FST gzip wrapper header".to_string(),
            ));
        }
        let gz_len = section_len - 16;
        let max_out = uncompress_len as usize;
        let mut gz_reader = reader.take(gz_len);
        let inflated = decompress_gzip_bounded(&mut gz_reader, max_out)?;
        if gz_reader.limit() != 0 {
            return Err(WaveDbError::FstParse(
                "FST gzip wrapper section length mismatch".to_string(),
            ));
        }
        if inflated.len() as u64 != uncompress_len {
            return Err(WaveDbError::FstParse(
                "FST gzip wrapper uncompressed length mismatch".to_string(),
            ));
        }
        let mut cursor = Cursor::new(inflated);
        validate_fst_stream(&mut cursor, 1)?;
        cursor.seek(SeekFrom::Start(0))?;
        return Ok(PreparedFst::Inflated(cursor));
    }

    reader.seek(SeekFrom::Start(0))?;
    validate_fst_stream(reader, 0)?;
    Ok(PreparedFst::Original)
}

/// Validates FST block headers, length fields, and handle bounds before handing the stream
/// to `fst-reader-0.17.1`, preventing untrusted `Vec::with_capacity` / `vec![..; n]` OOM aborts.
fn validate_fst_stream<R: Read + Seek>(reader: &mut R, depth: usize) -> WaveDbResult<()> {
    let file_len = reader.seek(SeekFrom::End(0))?;
    if file_len == 0 {
        return Err(WaveDbError::FstParse("empty FST stream".to_string()));
    }
    reader.seek(SeekFrom::Start(0))?;

    let mut saw_header = false;
    let mut saw_geometry = false;
    let mut saw_hierarchy = false;
    let mut cumulative_vc_uncomp = 0u64;
    let mut cumulative_tt_uncomp = 0u64;
    let mut cumulative_tt_bytes = 0u64;
    let mut cumulative_blackout_bytes = 0u64;

    loop {
        let pos = reader.stream_position()?;
        if pos >= file_len {
            break;
        }
        let block_tpe = read_u8_checked(reader)?;
        let section_start = reader.stream_position()?;

        if block_tpe == 254 {
            let msg = if depth > 0 {
                "nested FST gzip wrapper is not allowed"
            } else {
                "unexpected FST gzip wrapper block inside stream"
            };
            return Err(WaveDbError::FstParse(msg.to_string()));
        }

        let section_len = read_u64_be(reader)?;
        if block_tpe == 255 && section_len == 0 {
            break;
        }
        if section_len < 8 || section_start.saturating_add(section_len) > file_len {
            return Err(WaveDbError::FstParse(format!(
                "invalid FST section length {section_len} for block type {block_tpe}"
            )));
        }

        match block_tpe {
            0 => {
                // Header
                if section_len != HEADER_LENGTH {
                    return Err(WaveDbError::FstParse(format!(
                        "invalid FST header length {section_len}"
                    )));
                }
                let _start_time = read_u64_be(reader)?;
                let _end_time = read_u64_be(reader)?;
                let mut endian_buf = [0u8; 8];
                reader
                    .read_exact(&mut endian_buf)
                    .map_err(|_| WaveDbError::FstParse("truncated FST endian probe".to_string()))?;
                let le = f64::from_le_bytes(endian_buf);
                let be = f64::from_be_bytes(endian_buf);
                if (le - std::f64::consts::E).abs() > 1e-12
                    && (be - std::f64::consts::E).abs() > 1e-12
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST floating-point endian magic".to_string(),
                    ));
                }
                let _mem = read_u64_be(reader)?;
                let _scope_cnt = read_u64_be(reader)?;
                let _var_cnt = read_u64_be(reader)?;
                let max_handle = read_u64_be(reader)?;
                if max_handle > MAX_FST_HANDLES {
                    return Err(WaveDbError::FstParse(format!(
                        "FST header max_handle {max_handle} exceeds safety limit"
                    )));
                }
                saw_header = true;
            }
            1 | 5 | 8 => {
                // VcData / DynamicAlias / DynamicAlias2
                if section_len < 32 + 24 {
                    return Err(WaveDbError::FstParse(
                        "truncated FST value-change section".to_string(),
                    ));
                }
                // Check trailing time table footer
                reader.seek(SeekFrom::Start(section_start + section_len - 24))?;
                let tt_uncomp = read_u64_be(reader)?;
                let tt_comp = read_u64_be(reader)?;
                let tt_items = read_u64_be(reader)?;
                let tt_vec_bytes = tt_items.saturating_mul(8);
                if tt_uncomp > MAX_FST_ALLOC
                    || tt_comp > section_len.saturating_sub(32 + 24)
                    || tt_items > tt_uncomp.saturating_add(1)
                    || tt_vec_bytes > MAX_FST_ALLOC
                    || tt_uncomp.saturating_add(tt_vec_bytes) > MAX_FST_ALLOC
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST time table metadata".to_string(),
                    ));
                }
                cumulative_tt_uncomp = cumulative_tt_uncomp.saturating_add(tt_uncomp);
                cumulative_tt_bytes = cumulative_tt_bytes.saturating_add(tt_vec_bytes);
                if cumulative_tt_uncomp > MAX_FST_ALLOC || cumulative_tt_bytes > MAX_FST_ALLOC {
                    return Err(WaveDbError::FstParse(
                        "FST cumulative time table allocation exceeds limit".to_string(),
                    ));
                }

                // Check frame header at section_start + 32
                reader.seek(SeekFrom::Start(section_start + 32))?;
                let frame_uncomp = read_varint_u64_checked(reader)?;
                let frame_comp = read_varint_u64_checked(reader)?;
                let frame_max_handle = read_varint_u64_checked(reader)?;
                let frame_data_pos = reader.stream_position()?;
                let time_sec_start = section_start + section_len - (tt_comp + 24);
                if frame_uncomp > MAX_FST_ALLOC
                    || frame_max_handle > MAX_FST_HANDLES
                    || frame_data_pos.saturating_add(frame_comp) > time_sec_start
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST frame metadata".to_string(),
                    ));
                }

                // Check VC max_handle and chain length
                let vc_pos = frame_data_pos + frame_comp;
                reader.seek(SeekFrom::Start(vc_pos))?;
                let vc_max_handle = read_varint_u64_checked(reader)?;
                let vc_data_start = reader.stream_position()?;
                let _pack_type = read_u8_checked(reader)?;
                let waves_start = reader.stream_position()?;
                if vc_max_handle > MAX_FST_HANDLES
                    || vc_max_handle > file_len.saturating_mul(64).saturating_add(1024)
                {
                    return Err(WaveDbError::FstParse(format!(
                        "FST VC max_handle {vc_max_handle} exceeds safety limit"
                    )));
                }
                if time_sec_start < waves_start.saturating_add(8) {
                    return Err(WaveDbError::FstParse(
                        "invalid FST chain offset".to_string(),
                    ));
                }
                let chain_len_offset = time_sec_start - 8;
                reader.seek(SeekFrom::Start(chain_len_offset))?;
                let chain_comp_len = read_u64_be(reader)?;
                if chain_comp_len > MAX_FST_ALLOC || chain_comp_len > chain_len_offset - waves_start
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST signal chain length".to_string(),
                    ));
                }
                let chain_start = chain_len_offset - chain_comp_len;
                let last_table_entry = chain_start - vc_data_start;
                if last_table_entry > u64::from(u32::MAX) {
                    return Err(WaveDbError::FstParse(
                        "FST signal data span exceeds u32 offset range".to_string(),
                    ));
                }
                reader.seek(SeekFrom::Start(chain_start))?;
                let mut chain_bytes = vec![0u8; chain_comp_len as usize];
                reader
                    .read_exact(&mut chain_bytes)
                    .map_err(|_| WaveDbError::FstParse("truncated FST signal chain".to_string()))?;
                validate_vc_chain(
                    reader,
                    block_tpe,
                    &chain_bytes,
                    vc_max_handle,
                    vc_data_start,
                    last_table_entry as u32,
                    &mut cumulative_vc_uncomp,
                )?;
            }
            2 => {
                // Blackout
                if section_len < 9 {
                    return Err(WaveDbError::FstParse(
                        "truncated FST blackout section".to_string(),
                    ));
                }
                let num_blackouts = read_varint_u64_checked(reader)?;
                let blackout_bytes = num_blackouts.saturating_mul(16);
                cumulative_blackout_bytes =
                    cumulative_blackout_bytes.saturating_add(blackout_bytes);
                if num_blackouts > section_len
                    || blackout_bytes > MAX_FST_ALLOC
                    || cumulative_blackout_bytes > MAX_FST_ALLOC
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST blackout count".to_string(),
                    ));
                }
            }
            3 => {
                // Geometry
                if section_len < 24 {
                    return Err(WaveDbError::FstParse(
                        "truncated FST geometry section".to_string(),
                    ));
                }
                let uncomp_len = read_u64_be(reader)?;
                let max_handle = read_u64_be(reader)?;
                if uncomp_len > MAX_FST_ALLOC
                    || max_handle > MAX_FST_HANDLES
                    || max_handle > uncomp_len.saturating_add(1)
                {
                    return Err(WaveDbError::FstParse(
                        "invalid FST geometry bounds".to_string(),
                    ));
                }
                saw_geometry = true;
            }
            4 | 6 | 7 => {
                // Hierarchy (ZLib / LZ4 / LZ4Duo)
                if saw_hierarchy {
                    return Err(WaveDbError::FstParse(
                        "duplicate FST hierarchy section".to_string(),
                    ));
                }
                if section_len < 16 {
                    return Err(WaveDbError::FstParse(
                        "truncated FST hierarchy section".to_string(),
                    ));
                }
                let uncomp_len = read_u64_be(reader)?;
                if uncomp_len > MAX_FST_ALLOC {
                    return Err(WaveDbError::FstParse(
                        "FST hierarchy uncompressed length exceeds limit".to_string(),
                    ));
                }
                if block_tpe == 4 && section_len < 26 {
                    return Err(WaveDbError::FstParse(
                        "truncated FST gzip hierarchy block".to_string(),
                    ));
                }
                if block_tpe == 7 {
                    let compressed_len = section_len - 16;
                    if compressed_len == 0 {
                        return Err(WaveDbError::FstParse(
                            "truncated FST LZ4Duo hierarchy block".to_string(),
                        ));
                    }
                    let pos_before = reader.stream_position()?;
                    let lvl1_len = read_varint_u64_checked(reader)?;
                    let skiplen = reader.stream_position()?.saturating_sub(pos_before);
                    if skiplen > compressed_len || lvl1_len > MAX_FST_ALLOC {
                        return Err(WaveDbError::FstParse(
                            "FST LZ4Duo lvl1 length exceeds limit".to_string(),
                        ));
                    }
                }
                saw_hierarchy = true;
            }
            255 => {}
            _ => {
                return Err(WaveDbError::FstParse(format!(
                    "unknown FST block type {block_tpe}"
                )));
            }
        }

        reader.seek(SeekFrom::Start(section_start + section_len))?;
    }

    if !saw_header || !saw_geometry || !saw_hierarchy {
        return Err(WaveDbError::FstParse(
            "incomplete FST stream (missing header, geometry, or hierarchy)".to_string(),
        ));
    }

    reader.seek(SeekFrom::Start(0))?;
    Ok(())
}

fn validate_vc_chain<R: Read + Seek>(
    reader: &mut R,
    block_tpe: u8,
    chain_bytes: &[u8],
    vc_max_handle: u64,
    vc_data_start: u64,
    last_table_entry: u32,
    total_uncomp: &mut u64,
) -> WaveDbResult<()> {
    let mut slice = chain_bytes;
    let mut prev_offset: Option<u32> = None;

    if block_tpe == 8 {
        let mut idx = 0u64;
        while let Some(&kind) = slice.first() {
            if (kind & 1) == 1 {
                let shval = read_varint_i64_slice(&mut slice)? >> 1;
                if idx >= vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "FST DynamicAlias2 chain exceeds max_handle".to_string(),
                    ));
                }
                match shval.cmp(&0) {
                    Ordering::Greater => {
                        let base = i64::from(prev_offset.unwrap_or(0));
                        let new_off_i64 = base.checked_add(shval).ok_or_else(|| {
                            WaveDbError::FstParse("FST signal offset overflow".to_string())
                        })?;
                        if new_off_i64 <= 0 || new_off_i64 >= i64::from(last_table_entry) {
                            return Err(WaveDbError::FstParse(
                                "FST signal offset out of bounds".to_string(),
                            ));
                        }
                        let new_off = new_off_i64 as u32;
                        if let Some(po) = prev_offset {
                            validate_signal_pack_header(
                                reader,
                                vc_data_start + u64::from(po),
                                new_off - po,
                                total_uncomp,
                            )?;
                        }
                        prev_offset = Some(new_off);
                        idx += 1;
                    }
                    Ordering::Less => {
                        let alias = shval
                            .checked_neg()
                            .and_then(|v| v.checked_sub(1))
                            .ok_or_else(|| {
                                WaveDbError::FstParse(
                                    "invalid FST DynamicAlias2 alias index".to_string(),
                                )
                            })?;
                        if alias < 0 || (alias as u64) >= vc_max_handle {
                            return Err(WaveDbError::FstParse(
                                "FST DynamicAlias2 alias index out of bounds".to_string(),
                            ));
                        }
                        idx += 1;
                    }
                    Ordering::Equal => {
                        if vc_max_handle == 0 {
                            return Err(WaveDbError::FstParse(
                                "FST DynamicAlias2 alias on empty handle table".to_string(),
                            ));
                        }
                        idx += 1;
                    }
                }
            } else {
                let raw_val = read_varint_u32_slice(&mut slice)?;
                let zeros = raw_val >> 1;
                idx = idx.checked_add(u64::from(zeros)).ok_or_else(|| {
                    WaveDbError::FstParse("FST signal chain zero-run overflow".to_string())
                })?;
                if idx > vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "FST DynamicAlias2 zero-run exceeds max_handle".to_string(),
                    ));
                }
            }
        }
    } else {
        let mut table_len = 0u64;
        while !slice.is_empty() {
            let raw_val = read_varint_u32_slice(&mut slice)?;
            if raw_val == 0 {
                let raw_alias = read_varint_u32_slice(&mut slice)?;
                if raw_alias == 0 || u64::from(raw_alias - 1) >= vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "invalid FST signal alias index".to_string(),
                    ));
                }
                table_len = table_len.checked_add(1).ok_or_else(|| {
                    WaveDbError::FstParse("FST signal chain length overflow".to_string())
                })?;
                if table_len > vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "FST signal chain exceeds max_handle".to_string(),
                    ));
                }
            } else if (raw_val & 1) == 1 {
                let delta = raw_val >> 1;
                if delta == 0 {
                    return Err(WaveDbError::FstParse(
                        "invalid FST zero signal offset delta".to_string(),
                    ));
                }
                let new_off = prev_offset.unwrap_or(0).checked_add(delta).ok_or_else(|| {
                    WaveDbError::FstParse("FST signal offset overflow".to_string())
                })?;
                if new_off >= last_table_entry {
                    return Err(WaveDbError::FstParse(
                        "FST signal offset out of bounds".to_string(),
                    ));
                }
                if let Some(po) = prev_offset {
                    validate_signal_pack_header(
                        reader,
                        vc_data_start + u64::from(po),
                        new_off - po,
                        total_uncomp,
                    )?;
                }
                prev_offset = Some(new_off);
                table_len = table_len.checked_add(1).ok_or_else(|| {
                    WaveDbError::FstParse("FST signal chain length overflow".to_string())
                })?;
                if table_len > vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "FST signal chain exceeds max_handle".to_string(),
                    ));
                }
            } else {
                let zeros = raw_val >> 1;
                table_len = table_len.checked_add(u64::from(zeros)).ok_or_else(|| {
                    WaveDbError::FstParse("FST signal chain zero-run overflow".to_string())
                })?;
                if table_len > vc_max_handle {
                    return Err(WaveDbError::FstParse(
                        "FST signal chain zero-run exceeds max_handle".to_string(),
                    ));
                }
            }
        }
    }

    if let Some(po) = prev_offset {
        if po >= last_table_entry {
            return Err(WaveDbError::FstParse(
                "FST trailing signal offset out of bounds".to_string(),
            ));
        }
        validate_signal_pack_header(
            reader,
            vc_data_start + u64::from(po),
            last_table_entry - po,
            total_uncomp,
        )?;
    }

    Ok(())
}

fn validate_signal_pack_header<R: Read + Seek>(
    reader: &mut R,
    pos: u64,
    len: u32,
    total_uncomp: &mut u64,
) -> WaveDbResult<()> {
    reader.seek(SeekFrom::Start(pos))?;
    let mut acc = 0u32;
    let mut skiplen = 0u32;
    for ii in 0..5u32 {
        let b = read_u8_checked(reader)?;
        acc |= u32::from(b & 0x7f) << (7 * ii);
        skiplen += 1;
        if (b & 0x80) == 0 {
            if skiplen > len {
                return Err(WaveDbError::FstParse(
                    "FST signal pack header exceeds chunk length".to_string(),
                ));
            }
            if u64::from(acc) > MAX_FST_ALLOC {
                return Err(WaveDbError::FstParse(
                    "FST signal pack uncompressed length exceeds limit".to_string(),
                ));
            }
            let chunk_uncomp = if acc == 0 {
                u64::from(len)
            } else {
                u64::from(acc)
            };
            *total_uncomp = total_uncomp.saturating_add(chunk_uncomp);
            if *total_uncomp > MAX_FST_ALLOC {
                return Err(WaveDbError::FstParse(
                    "FST cumulative signal pack uncompressed length exceeds limit".to_owned(),
                ));
            }
            return Ok(());
        }
    }
    Err(WaveDbError::FstParse(
        "overlong FST signal pack varint".to_string(),
    ))
}

fn read_varint_u32_slice(bytes: &mut &[u8]) -> WaveDbResult<u32> {
    let mut res = 0u32;
    for ii in 0..5u32 {
        let Some((&b, rest)) = bytes.split_first() else {
            return Err(WaveDbError::FstParse(
                "truncated u32 FST varint".to_string(),
            ));
        };
        *bytes = rest;
        res |= u32::from(b & 0x7f) << (7 * ii);
        if (b & 0x80) == 0 {
            return Ok(res);
        }
    }
    Err(WaveDbError::FstParse("overlong u32 FST varint".to_string()))
}

fn read_varint_i64_slice(bytes: &mut &[u8]) -> WaveDbResult<i64> {
    let mut res = 0u64;
    for ii in 0..10u32 {
        let Some((&b, rest)) = bytes.split_first() else {
            return Err(WaveDbError::FstParse(
                "truncated signed FST varint".to_string(),
            ));
        };
        *bytes = rest;
        let shift_by = 7 * ii;
        res |= u64::from(b & 0x7f) << shift_by;
        if (b & 0x80) == 0 {
            if (b & 0x40) != 0 && (shift_by + 7) < u64::BITS {
                res |= u64::MAX << (shift_by + 7);
            }
            return Ok(res as i64);
        }
    }
    Err(WaveDbError::FstParse(
        "overlong signed FST varint".to_string(),
    ))
}

const fn make_crc32_table() -> [u32; 256] {
    let mut table = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        let mut crc = i as u32;
        let mut bit = 0;
        while bit < 8 {
            if (crc & 1) != 0 {
                crc = (crc >> 1) ^ 0xedb8_8320;
            } else {
                crc >>= 1;
            }
            bit += 1;
        }
        table[i] = crc;
        i += 1;
    }
    table
}

const CRC32_TABLE: [u32; 256] = make_crc32_table();

struct Crc32 {
    state: u32,
}

impl Crc32 {
    const fn new() -> Self {
        Self { state: 0xffff_ffff }
    }

    fn update(&mut self, bytes: &[u8]) {
        let mut crc = self.state;
        for &b in bytes {
            let idx = ((crc ^ u32::from(b)) & 0xff) as usize;
            crc = (crc >> 8) ^ CRC32_TABLE[idx];
        }
        self.state = crc;
    }

    const fn finalize(self) -> u32 {
        !self.state
    }
}

/// Bounded pure-`std` RFC 1952 (gzip) + RFC 1951 (DEFLATE) decoder.
fn decompress_gzip_bounded<R: Read>(reader: &mut R, max_output: usize) -> WaveDbResult<Vec<u8>> {
    read_rfc1952_header(reader)?;
    let (out, mut br) = inflate_deflate_bounded(reader, max_output)?;
    br.align_to_byte();
    let mut trailer = [0u8; 8];
    br.read_aligned_exact(&mut trailer)
        .map_err(|_| WaveDbError::FstParse("truncated FST gzip trailer".to_string()))?;
    let expected_crc = u32::from_le_bytes([trailer[0], trailer[1], trailer[2], trailer[3]]);
    let expected_isize = u32::from_le_bytes([trailer[4], trailer[5], trailer[6], trailer[7]]);
    let mut crc = Crc32::new();
    crc.update(&out);
    if crc.finalize() != expected_crc {
        return Err(WaveDbError::FstParse(
            "FST gzip trailer CRC32 mismatch".to_string(),
        ));
    }
    if (out.len() as u32) != expected_isize {
        return Err(WaveDbError::FstParse(
            "FST gzip trailer ISIZE mismatch".to_string(),
        ));
    }
    Ok(out)
}

fn read_rfc1952_header<R: Read>(reader: &mut R) -> WaveDbResult<()> {
    let mut hdr = [0u8; 10];
    reader
        .read_exact(&mut hdr)
        .map_err(|_| WaveDbError::FstParse("truncated FST gzip header".to_string()))?;
    if hdr[0] != 0x1f || hdr[1] != 0x8b {
        return Err(WaveDbError::FstParse(
            "invalid FST gzip magic bytes".to_string(),
        ));
    }
    if hdr[2] != 8 {
        return Err(WaveDbError::FstParse(format!(
            "unsupported FST gzip compression method {}",
            hdr[2]
        )));
    }
    let flg = hdr[3];
    if (flg & 0xe0) != 0 {
        return Err(WaveDbError::FstParse(format!(
            "invalid FST gzip header flags 0x{flg:02x}"
        )));
    }
    let mut hdr_crc = Crc32::new();
    hdr_crc.update(&hdr);
    if (flg & 0x04) != 0 {
        let mut xlen_buf = [0u8; 2];
        reader
            .read_exact(&mut xlen_buf)
            .map_err(|_| WaveDbError::FstParse("truncated FST gzip FEXTRA length".to_string()))?;
        hdr_crc.update(&xlen_buf);
        let mut rem = usize::from(u16::from_le_bytes(xlen_buf));
        let mut scratch = [0u8; 256];
        while rem > 0 {
            let chunk = rem.min(scratch.len());
            reader
                .read_exact(&mut scratch[..chunk])
                .map_err(|_| WaveDbError::FstParse("truncated FST gzip FEXTRA data".to_string()))?;
            hdr_crc.update(&scratch[..chunk]);
            rem -= chunk;
        }
    }
    if (flg & 0x08) != 0 {
        skip_gzip_cstr(reader, "FNAME", &mut hdr_crc)?;
    }
    if (flg & 0x10) != 0 {
        skip_gzip_cstr(reader, "FCOMMENT", &mut hdr_crc)?;
    }
    if (flg & 0x02) != 0 {
        let mut crc16 = [0u8; 2];
        reader
            .read_exact(&mut crc16)
            .map_err(|_| WaveDbError::FstParse("truncated FST gzip FHCRC".to_string()))?;
        let expected_crc16 = (hdr_crc.finalize() & 0xffff) as u16;
        if u16::from_le_bytes(crc16) != expected_crc16 {
            return Err(WaveDbError::FstParse(
                "FST gzip header FHCRC mismatch".to_string(),
            ));
        }
    }
    Ok(())
}

fn skip_gzip_cstr<R: Read>(reader: &mut R, field: &str, hdr_crc: &mut Crc32) -> WaveDbResult<()> {
    for _ in 0..65_536 {
        let b = read_u8_checked(reader)?;
        hdr_crc.update(&[b]);
        if b == 0 {
            return Ok(());
        }
    }
    Err(WaveDbError::FstParse(format!(
        "unterminated FST gzip {field} field"
    )))
}

struct DeflateBitReader<'a, R: Read> {
    reader: &'a mut R,
    bit_buf: u64,
    bit_cnt: u8,
}

impl<'a, R: Read> DeflateBitReader<'a, R> {
    const fn new(reader: &'a mut R) -> Self {
        Self {
            reader,
            bit_buf: 0,
            bit_cnt: 0,
        }
    }

    fn ensure_bits(&mut self, n: u8) -> WaveDbResult<()> {
        while self.bit_cnt < n {
            let mut b = [0u8; 1];
            self.reader.read_exact(&mut b).map_err(|_| {
                WaveDbError::FstParse("unexpected EOF in FST gzip deflate stream".to_string())
            })?;
            self.bit_buf |= u64::from(b[0]) << self.bit_cnt;
            self.bit_cnt += 8;
        }
        Ok(())
    }

    fn read_bits(&mut self, n: u8) -> WaveDbResult<u32> {
        if n == 0 {
            return Ok(0);
        }
        self.ensure_bits(n)?;
        let mask = (1u64 << n) - 1;
        let val = (self.bit_buf & mask) as u32;
        self.bit_buf >>= n;
        self.bit_cnt -= n;
        Ok(val)
    }

    fn read_bit(&mut self) -> WaveDbResult<u32> {
        if self.bit_cnt == 0 {
            let mut b = [0u8; 1];
            self.reader.read_exact(&mut b).map_err(|_| {
                WaveDbError::FstParse("unexpected EOF in FST gzip deflate stream".to_string())
            })?;
            self.bit_buf = u64::from(b[0]);
            self.bit_cnt = 8;
        }
        let bit = (self.bit_buf & 1) as u32;
        self.bit_buf >>= 1;
        self.bit_cnt -= 1;
        Ok(bit)
    }

    fn align_to_byte(&mut self) {
        let drop_bits = self.bit_cnt & 7;
        self.bit_buf >>= drop_bits;
        self.bit_cnt -= drop_bits;
    }

    fn read_aligned_byte(&mut self) -> WaveDbResult<u8> {
        if self.bit_cnt >= 8 {
            let b = (self.bit_buf & 0xff) as u8;
            self.bit_buf >>= 8;
            self.bit_cnt -= 8;
            Ok(b)
        } else {
            let mut b = [0u8; 1];
            self.reader.read_exact(&mut b).map_err(|_| {
                WaveDbError::FstParse("unexpected EOF in FST gzip stored block".to_string())
            })?;
            Ok(b[0])
        }
    }

    fn read_aligned_u16_le(&mut self) -> WaveDbResult<u16> {
        let lo = self.read_aligned_byte()?;
        let hi = self.read_aligned_byte()?;
        Ok(u16::from_le_bytes([lo, hi]))
    }

    fn read_aligned_exact(&mut self, dst: &mut [u8]) -> WaveDbResult<()> {
        let mut idx = 0;
        while self.bit_cnt >= 8 && idx < dst.len() {
            dst[idx] = (self.bit_buf & 0xff) as u8;
            self.bit_buf >>= 8;
            self.bit_cnt -= 8;
            idx += 1;
        }
        if idx < dst.len() {
            self.reader.read_exact(&mut dst[idx..]).map_err(|_| {
                WaveDbError::FstParse("unexpected EOF in FST gzip stored block".to_string())
            })?;
        }
        Ok(())
    }
}

const MAX_DEFLATE_BITS: usize = 15;

struct HuffmanTable {
    counts: [u16; MAX_DEFLATE_BITS + 1],
    symbols: Vec<u16>,
    has_codes: bool,
}

impl HuffmanTable {
    fn build(lengths: &[u8]) -> WaveDbResult<Self> {
        let mut counts = [0u16; MAX_DEFLATE_BITS + 1];
        for &len in lengths {
            let l = usize::from(len);
            if l > MAX_DEFLATE_BITS {
                return Err(WaveDbError::FstParse(
                    "DEFLATE Huffman code length exceeds 15".to_string(),
                ));
            }
            counts[l] += 1;
        }

        let total_nonzero: u16 = counts[1..].iter().sum();
        if total_nonzero == 0 {
            return Ok(Self {
                counts,
                symbols: Vec::new(),
                has_codes: false,
            });
        }

        let mut left = 1i32;
        for &c in &counts[1..] {
            left <<= 1;
            left -= i32::from(c);
            if left < 0 {
                return Err(WaveDbError::FstParse(
                    "oversubscribed DEFLATE Huffman tree".to_string(),
                ));
            }
        }

        let mut offs = [0u16; MAX_DEFLATE_BITS + 1];
        for len in 1..MAX_DEFLATE_BITS {
            offs[len + 1] = offs[len] + counts[len];
        }

        let mut symbols = vec![0u16; usize::from(total_nonzero)];
        for (sym, &len) in lengths.iter().enumerate() {
            if len != 0 {
                let l = usize::from(len);
                let idx = usize::from(offs[l]);
                offs[l] += 1;
                if let Some(slot) = symbols.get_mut(idx) {
                    *slot = sym as u16;
                }
            }
        }

        Ok(Self {
            counts,
            symbols,
            has_codes: true,
        })
    }

    fn decode<R: Read>(&self, br: &mut DeflateBitReader<'_, R>) -> WaveDbResult<u16> {
        if !self.has_codes {
            return Err(WaveDbError::FstParse(
                "DEFLATE symbol decoded from empty Huffman tree".to_string(),
            ));
        }
        let mut code = 0i32;
        let mut first = 0i32;
        let mut index = 0usize;
        for &c in &self.counts[1..] {
            code |= br.read_bit()? as i32;
            let count = i32::from(c);
            if code - count < first {
                let sym_idx = index + (code - first) as usize;
                return self.symbols.get(sym_idx).copied().ok_or_else(|| {
                    WaveDbError::FstParse("DEFLATE Huffman symbol out of bounds".to_string())
                });
            }
            index += count as usize;
            first += count;
            first <<= 1;
            code <<= 1;
        }
        Err(WaveDbError::FstParse(
            "invalid DEFLATE Huffman code".to_string(),
        ))
    }
}

fn fixed_huffman_tables() -> WaveDbResult<(HuffmanTable, HuffmanTable)> {
    let mut lit_lens = [0u8; 288];
    lit_lens[..=143].fill(8);
    lit_lens[144..=255].fill(9);
    lit_lens[256..=279].fill(7);
    lit_lens[280..=287].fill(8);
    let dist_lens = [5u8; 32];
    Ok((
        HuffmanTable::build(&lit_lens)?,
        HuffmanTable::build(&dist_lens)?,
    ))
}

fn dynamic_huffman_tables<R: Read>(
    br: &mut DeflateBitReader<'_, R>,
) -> WaveDbResult<(HuffmanTable, HuffmanTable)> {
    const CL_ORDER: [usize; 19] = [
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15,
    ];

    let hlit = br.read_bits(5)? as usize + 257;
    let hdist = br.read_bits(5)? as usize + 1;
    let hclen = br.read_bits(4)? as usize + 4;
    if hlit > 288 || hdist > 32 || hclen > 19 {
        return Err(WaveDbError::FstParse(
            "invalid DEFLATE dynamic Huffman header counts".to_string(),
        ));
    }

    let mut cl_lens = [0u8; 19];
    for &idx in CL_ORDER.iter().take(hclen) {
        cl_lens[idx] = br.read_bits(3)? as u8;
    }
    let cl_tree = HuffmanTable::build(&cl_lens)?;

    let total_codes = hlit + hdist;
    let mut lengths = Vec::with_capacity(total_codes);
    while lengths.len() < total_codes {
        let sym = cl_tree.decode(br)?;
        match sym {
            0..=15 => lengths.push(sym as u8),
            16 => {
                let Some(&prev) = lengths.last() else {
                    return Err(WaveDbError::FstParse(
                        "DEFLATE repeat code 16 without preceding length".to_string(),
                    ));
                };
                let repeat = br.read_bits(2)? as usize + 3;
                if lengths.len() + repeat > total_codes {
                    return Err(WaveDbError::FstParse(
                        "DEFLATE code length repeat overflows table".to_string(),
                    ));
                }
                lengths.resize(lengths.len() + repeat, prev);
            }
            17 => {
                let repeat = br.read_bits(3)? as usize + 3;
                if lengths.len() + repeat > total_codes {
                    return Err(WaveDbError::FstParse(
                        "DEFLATE zero repeat overflows table".to_string(),
                    ));
                }
                lengths.resize(lengths.len() + repeat, 0);
            }
            18 => {
                let repeat = br.read_bits(7)? as usize + 11;
                if lengths.len() + repeat > total_codes {
                    return Err(WaveDbError::FstParse(
                        "DEFLATE long zero repeat overflows table".to_string(),
                    ));
                }
                lengths.resize(lengths.len() + repeat, 0);
            }
            _ => {
                return Err(WaveDbError::FstParse(
                    "invalid DEFLATE code-length symbol".to_string(),
                ));
            }
        }
    }

    if lengths.get(256).copied().unwrap_or(0) == 0 {
        return Err(WaveDbError::FstParse(
            "DEFLATE dynamic table missing end-of-block symbol".to_string(),
        ));
    }

    let lit_tree = HuffmanTable::build(&lengths[..hlit])?;
    let dist_tree = HuffmanTable::build(&lengths[hlit..])?;
    Ok((lit_tree, dist_tree))
}

fn decode_huffman_block<R: Read>(
    br: &mut DeflateBitReader<'_, R>,
    lit_tree: &HuffmanTable,
    dist_tree: &HuffmanTable,
    out: &mut Vec<u8>,
    max_output: usize,
) -> WaveDbResult<()> {
    const LEN_BASE: [u16; 29] = [
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115,
        131, 163, 195, 227, 258,
    ];
    const LEN_EXTRA: [u8; 29] = [
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0,
    ];
    const DIST_BASE: [u16; 30] = [
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537,
        2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577,
    ];
    const DIST_EXTRA: [u8; 30] = [
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12,
        13, 13,
    ];

    loop {
        let sym = lit_tree.decode(br)?;
        match sym.cmp(&256) {
            Ordering::Less => {
                if out.len() >= max_output {
                    return Err(WaveDbError::FstParse(
                        "FST gzip stream exceeded uncompressed length bound".to_string(),
                    ));
                }
                out.push(sym as u8);
            }
            Ordering::Equal => return Ok(()),
            Ordering::Greater => {
                let lidx = usize::from(sym - 257);
                let (&len_base, &len_extra) =
                    LEN_BASE.get(lidx).zip(LEN_EXTRA.get(lidx)).ok_or_else(|| {
                        WaveDbError::FstParse(format!("invalid DEFLATE length symbol {sym}"))
                    })?;
                let length = usize::from(len_base) + br.read_bits(len_extra)? as usize;

                let dsym = usize::from(dist_tree.decode(br)?);
                let (&dist_base, &dist_extra) = DIST_BASE
                    .get(dsym)
                    .zip(DIST_EXTRA.get(dsym))
                    .ok_or_else(|| {
                        WaveDbError::FstParse(format!("invalid DEFLATE distance symbol {dsym}"))
                    })?;
                let dist = usize::from(dist_base) + br.read_bits(dist_extra)? as usize;

                if dist == 0 || dist > out.len() {
                    return Err(WaveDbError::FstParse(
                        "DEFLATE back-reference distance out of range".to_string(),
                    ));
                }
                if out.len().saturating_add(length) > max_output {
                    return Err(WaveDbError::FstParse(
                        "FST gzip stream exceeded uncompressed length bound".to_string(),
                    ));
                }
                for _ in 0..length {
                    let b = out[out.len() - dist];
                    out.push(b);
                }
            }
        }
    }
}

fn inflate_deflate_bounded<R: Read>(
    reader: &mut R,
    max_output: usize,
) -> WaveDbResult<(Vec<u8>, DeflateBitReader<'_, R>)> {
    let mut br = DeflateBitReader::new(reader);
    let mut out = Vec::with_capacity(max_output.min(65_536));

    loop {
        let bfinal = br.read_bits(1)?;
        let btype = br.read_bits(2)?;
        match btype {
            0 => {
                br.align_to_byte();
                let len = br.read_aligned_u16_le()?;
                let nlen = br.read_aligned_u16_le()?;
                if (len ^ nlen) != 0xffff {
                    return Err(WaveDbError::FstParse(
                        "invalid DEFLATE stored block length complement".to_string(),
                    ));
                }
                let len_usize = usize::from(len);
                if out.len().saturating_add(len_usize) > max_output {
                    return Err(WaveDbError::FstParse(
                        "FST gzip stream exceeded uncompressed length bound".to_string(),
                    ));
                }
                let start = out.len();
                out.resize(start + len_usize, 0);
                br.read_aligned_exact(&mut out[start..])?;
            }
            1 => {
                let (lit_tree, dist_tree) = fixed_huffman_tables()?;
                decode_huffman_block(&mut br, &lit_tree, &dist_tree, &mut out, max_output)?;
            }
            2 => {
                let (lit_tree, dist_tree) = dynamic_huffman_tables(&mut br)?;
                decode_huffman_block(&mut br, &lit_tree, &dist_tree, &mut out, max_output)?;
            }
            _ => {
                return Err(WaveDbError::FstParse(
                    "invalid reserved DEFLATE block type 3".to_string(),
                ));
            }
        }
        if bfinal != 0 {
            break;
        }
    }

    Ok((out, br))
}

fn read_u8_checked<R: Read>(reader: &mut R) -> WaveDbResult<u8> {
    let mut buf = [0u8; 1];
    reader
        .read_exact(&mut buf)
        .map_err(|_| WaveDbError::FstParse("unexpected EOF in FST stream".to_string()))?;
    Ok(buf[0])
}

fn read_u64_be<R: Read>(reader: &mut R) -> WaveDbResult<u64> {
    let mut buf = [0u8; 8];
    reader
        .read_exact(&mut buf)
        .map_err(|_| WaveDbError::FstParse("unexpected EOF reading FST u64".to_string()))?;
    Ok(u64::from_be_bytes(buf))
}

fn read_varint_u64_checked<R: Read>(reader: &mut R) -> WaveDbResult<u64> {
    let mut acc = 0u64;
    for shift_step in 0..10u32 {
        let b = read_u8_checked(reader)?;
        acc |= u64::from(b & 0x7f) << (7 * shift_step);
        if (b & 0x80) == 0 {
            return Ok(acc);
        }
    }
    Err(WaveDbError::FstParse("overlong FST varint".to_string()))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gzip_decoder_handles_stored_with_optional_flags_and_bounds() {
        let payload = b"svrun-stored-gzip-payload";
        let mut gz = vec![
            0x1f, 0x8b, 0x08, 0x1e, // FLG = FHCRC | FEXTRA | FNAME | FCOMMENT
            0, 0, 0, 0, 0, 255, // MTIME, XFL, OS
        ];
        // FEXTRA (len=3)
        gz.extend_from_slice(&3u16.to_le_bytes());
        gz.extend_from_slice(b"EXT");
        // FNAME
        gz.extend_from_slice(b"trace.fst\0");
        // FCOMMENT
        gz.extend_from_slice(b"comment\0");
        // FHCRC (2 bytes = low 16 bits of header CRC32)
        let mut hdr_crc = Crc32::new();
        hdr_crc.update(&gz);
        let fhcrc = (hdr_crc.finalize() & 0xffff) as u16;
        gz.extend_from_slice(&fhcrc.to_le_bytes());
        // Stored final DEFLATE block
        gz.push(0x01);
        let len = payload.len() as u16;
        gz.extend_from_slice(&len.to_le_bytes());
        gz.extend_from_slice(&(!len).to_le_bytes());
        gz.extend_from_slice(payload);
        // RFC 1952 trailer: CRC32 + ISIZE
        let mut body_crc = Crc32::new();
        body_crc.update(payload);
        gz.extend_from_slice(&body_crc.finalize().to_le_bytes());
        gz.extend_from_slice(&(payload.len() as u32).to_le_bytes());

        let mut cur = Cursor::new(&gz);
        let out = decompress_gzip_bounded(&mut cur, payload.len()).unwrap();
        assert_eq!(out, payload);

        // Bound strictly enforced
        let mut cur_small = Cursor::new(&gz);
        assert!(decompress_gzip_bounded(&mut cur_small, payload.len() - 1).is_err());

        // Missing 8-byte trailer rejected
        let gz_no_trailer = &gz[..gz.len() - 8];
        assert!(decompress_gzip_bounded(&mut Cursor::new(gz_no_trailer), payload.len()).is_err());

        // Mismatched CRC32 rejected
        let mut gz_bad_crc = gz.clone();
        let trailer_start = gz_bad_crc.len() - 8;
        gz_bad_crc[trailer_start] ^= 0x01;
        assert!(decompress_gzip_bounded(&mut Cursor::new(&gz_bad_crc), payload.len()).is_err());

        // Mismatched ISIZE rejected
        let mut gz_bad_isize = gz.clone();
        let isize_idx = gz_bad_isize.len() - 1;
        gz_bad_isize[isize_idx] ^= 0x01;
        assert!(decompress_gzip_bounded(&mut Cursor::new(&gz_bad_isize), payload.len()).is_err());

        // Mismatched FHCRC rejected
        let mut gz_bad_fhcrc = gz;
        let fhcrc_idx = 10 + 2 + 3 + b"trace.fst\0".len() + b"comment\0".len();
        gz_bad_fhcrc[fhcrc_idx] ^= 0x01;
        assert!(decompress_gzip_bounded(&mut Cursor::new(&gz_bad_fhcrc), payload.len()).is_err());
    }

    #[test]
    fn gzip_decoder_handles_fixed_and_dynamic_huffman_streams() {
        // BTYPE=1 (fixed Huffman) for b"ABCABCABCABC!"
        let gz_fix: [u8; 26] = [
            31, 139, 8, 0, 0, 0, 0, 0, 4, 19, 115, 116, 114, 118, 132, 33, 69, 0, 97, 71, 167, 162,
            13, 0, 0, 0,
        ];
        assert_eq!((gz_fix[10] >> 1) & 3, 1);
        let out_fix = decompress_gzip_bounded(&mut Cursor::new(&gz_fix), 64).unwrap();
        assert_eq!(out_fix, b"ABCABCABCABC!");
        assert!(decompress_gzip_bounded(&mut Cursor::new(&gz_fix), 5).is_err());

        // BTYPE=2 (dynamic Huffman) for 600-byte deterministic LCG sequence
        let gz_dyn: [u8; 493] = [
            31, 139, 8, 0, 0, 0, 0, 0, 2, 19, 13, 207, 7, 130, 162, 48, 0, 0, 192, 132, 34, 72,
            111, 98, 22, 165, 247, 72, 137, 116, 80, 195, 255, 127, 117, 55, 63, 24, 227, 37, 238,
            109, 169, 239, 146, 67, 99, 221, 125, 201, 50, 206, 124, 142, 65, 42, 200, 120, 215,
            128, 249, 30, 186, 104, 162, 156, 193, 182, 132, 122, 181, 7, 252, 141, 10, 249, 220,
            74, 227, 163, 106, 6, 7, 118, 253, 57, 56, 119, 246, 64, 211, 253, 99, 149, 234, 45,
            201, 98, 144, 18, 190, 209, 159, 24, 13, 84, 155, 140, 233, 186, 221, 208, 13, 64, 38,
            234, 12, 104, 83, 236, 70, 165, 190, 104, 43, 160, 92, 211, 77, 119, 51, 99, 236, 112,
            124, 203, 122, 92, 196, 192, 8, 29, 149, 180, 74, 147, 245, 165, 48, 91, 208, 219, 37,
            222, 132, 250, 26, 94, 208, 47, 48, 17, 193, 205, 167, 248, 200, 225, 239, 114, 216,
            149, 125, 49, 118, 255, 117, 12, 47, 232, 200, 239, 252, 194, 230, 149, 89, 166, 135,
            146, 2, 167, 80, 186, 218, 171, 29, 137, 240, 248, 113, 204, 232, 144, 106, 165, 158,
            102, 255, 20, 252, 212, 150, 18, 43, 221, 244, 135, 248, 97, 160, 135, 63, 159, 148,
            45, 116, 174, 172, 235, 26, 53, 180, 27, 113, 170, 53, 223, 198, 208, 34, 158, 16, 197,
            210, 150, 89, 68, 106, 32, 238, 89, 124, 210, 23, 165, 138, 82, 122, 92, 35, 176, 67,
            228, 230, 91, 31, 128, 159, 34, 137, 55, 99, 252, 246, 59, 22, 64, 206, 163, 81, 193,
            80, 133, 190, 153, 20, 215, 225, 24, 12, 22, 100, 214, 72, 184, 51, 161, 129, 191, 9,
            20, 193, 29, 171, 58, 76, 110, 218, 138, 204, 92, 238, 15, 171, 95, 10, 134, 137, 255,
            70, 32, 155, 18, 238, 140, 113, 9, 202, 239, 42, 10, 111, 169, 19, 230, 75, 52, 229,
            241, 254, 108, 147, 240, 175, 144, 183, 96, 97, 90, 182, 96, 67, 3, 138, 141, 60, 140,
            17, 243, 128, 159, 251, 220, 151, 26, 198, 11, 154, 54, 255, 57, 150, 131, 108, 110,
            101, 236, 202, 220, 33, 73, 133, 167, 221, 246, 99, 127, 175, 246, 72, 130, 198, 9,
            134, 236, 32, 43, 109, 218, 150, 12, 222, 21, 147, 98, 43, 5, 207, 158, 240, 25, 177,
            64, 209, 122, 234, 246, 42, 179, 140, 11, 217, 171, 187, 42, 143, 179, 31, 169, 240,
            91, 157, 209, 73, 158, 139, 136, 192, 246, 218, 228, 142, 51, 125, 217, 153, 173, 54,
            90, 142, 65, 52, 66, 80, 185, 139, 77, 252, 152, 231, 48, 14, 237, 7, 72, 86, 212, 219,
            230, 30, 75, 201, 124, 255, 191, 204, 127, 240, 75, 138, 197, 175, 254, 1, 202, 247,
            92, 78, 88, 2, 0, 0,
        ];
        assert_eq!((gz_dyn[10] >> 1) & 3, 2);
        let mut expected = Vec::with_capacity(600);
        let mut x: u32 = 123_456_789;
        for _ in 0..600 {
            x = (1_103_515_245u32.wrapping_mul(x).wrapping_add(12_345)) & 0x7fff_ffff;
            expected.push(((x >> 16) & 0x3f) as u8);
        }
        let out_dyn = decompress_gzip_bounded(&mut Cursor::new(&gz_dyn), 600).unwrap();
        assert_eq!(out_dyn, expected);
        assert!(decompress_gzip_bounded(&mut Cursor::new(&gz_dyn), 599).is_err());
    }
}
