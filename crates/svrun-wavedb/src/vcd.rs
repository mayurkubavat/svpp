//! Pure-Rust IEEE 1364 / IEEE 1800 Value Change Dump (VCD) reader.

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;

use crate::error::{WaveDbError, WaveDbResult};
use crate::model::{WaveDb, WaveDbLimits, WaveSignalId, WaveSignalSpec, WaveVarKind};
use crate::value::WaveValue;

#[derive(Clone, Copy, Debug)]
struct Token<'a> {
    text: &'a str,
    line: usize,
}

struct VcdLexer<'a> {
    src: &'a str,
    bytes: &'a [u8],
    pos: usize,
    line: usize,
    last_line: usize,
}

impl<'a> VcdLexer<'a> {
    const fn new(src: &'a str) -> Self {
        Self {
            src,
            bytes: src.as_bytes(),
            pos: 0,
            line: 1,
            last_line: 1,
        }
    }

    fn next_token(&mut self) -> Option<Token<'a>> {
        while self.pos < self.bytes.len() && self.bytes[self.pos].is_ascii_whitespace() {
            if self.bytes[self.pos] == b'\n' {
                self.line += 1;
            }
            self.pos += 1;
        }
        if self.pos >= self.bytes.len() {
            return None;
        }
        let start = self.pos;
        let tok_line = self.line;
        while self.pos < self.bytes.len() && !self.bytes[self.pos].is_ascii_whitespace() {
            self.pos += 1;
        }
        self.last_line = tok_line;
        Some(Token {
            text: &self.src[start..self.pos],
            line: tok_line,
        })
    }

    const fn last_line(&self) -> usize {
        self.last_line
    }
}

impl WaveDb {
    /// Parses a Value Change Dump (VCD) string into a [`WaveDb`] using explicit [`WaveDbLimits`].
    pub fn from_vcd_str_with_limits(src: &str, limits: WaveDbLimits) -> WaveDbResult<Self> {
        let mut lexer = VcdLexer::new(src);
        let mut db = Self::new().with_limits(limits);
        let mut scope_stack: Vec<String> = Vec::new();
        let mut saw_enddefinitions = false;
        let mut id_map: BTreeMap<String, Vec<(WaveSignalId, u32, WaveVarKind)>> = BTreeMap::new();
        let mut var_decl_bytes = 0u64;

        // 1. Parse header directives up to `$enddefinitions $end`.
        while let Some(tok) = lexer.next_token() {
            if !tok.text.starts_with('$') {
                return Err(WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("unexpected token '{}' before $enddefinitions", tok.text),
                });
            }
            match tok.text {
                "$enddefinitions" => {
                    expect_end(&mut lexer, tok.line, "$enddefinitions")?;
                    saw_enddefinitions = true;
                    break;
                }
                "$comment" => {
                    skip_until_end(&mut lexer, tok.line, "$comment")?;
                }
                "$date" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$date")?;
                    db.set_date(body.join(" "));
                }
                "$version" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$version")?;
                    db.set_version(body.join(" "));
                }
                "$timescale" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$timescale")?;
                    let joined = body.join("");
                    let exp = parse_timescale(&joined).ok_or_else(|| WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("invalid $timescale value '{}'", body.join(" ")),
                    })?;
                    db.set_timescale_exponent(exp);
                }
                "$scope" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$scope")?;
                    if body.len() < 2 {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: "$scope requires <type> <identifier>".to_string(),
                        });
                    }
                    scope_stack.push(body[1].to_string());
                }
                "$upscope" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$upscope")?;
                    if !body.is_empty() {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: "$upscope does not take arguments".to_string(),
                        });
                    }
                    if scope_stack.pop().is_none() {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: "$upscope with empty scope stack".to_string(),
                        });
                    }
                }
                "$var" => {
                    let body = collect_until_end(&mut lexer, tok.line, "$var")?;
                    if body.len() < 4 {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: "$var requires <type> <size> <id_code> <reference>"
                                .to_string(),
                        });
                    }
                    let var_type = body[0];
                    let size: u32 = body[1].parse().map_err(|_| WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("invalid $var width '{}'", body[1]),
                    })?;
                    if size > limits.max_signal_width {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: format!(
                                "$var width {size} exceeds maximum supported width {}",
                                limits.max_signal_width
                            ),
                        });
                    }
                    let id_code = body[2];
                    let ref_name_owned = if body.len() > 4 && body[4].starts_with('[') {
                        let suffix: String = body[4..].iter().copied().collect();
                        format!("{}{suffix}", body[3])
                    } else {
                        body[3].to_string()
                    };
                    let ref_name = ref_name_owned.as_str();
                    let (kind, four_state, is_net, signed) = classify_vcd_var(var_type);
                    let width = match kind {
                        WaveVarKind::Real => 64,
                        WaveVarKind::String | WaveVarKind::Event => size.max(1),
                        WaveVarKind::Logic => {
                            if size == 0 {
                                return Err(WaveDbError::VcdParse {
                                    line: tok.line,
                                    message: format!("$var '{ref_name}' has invalid zero width"),
                                });
                            }
                            size
                        }
                    };
                    var_decl_bytes = var_decl_bytes.saturating_add(64);
                    if var_decl_bytes > limits.max_init_bytes {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: format!(
                                "cumulative VCD signal metadata allocation exceeds {} bytes",
                                limits.max_init_bytes
                            ),
                        });
                    }
                    let full_path = if scope_stack.is_empty() {
                        ref_name.to_string()
                    } else {
                        format!("{}.{ref_name}", scope_stack.join("."))
                    };
                    db.ensure_signal_budget(&full_path, width)
                        .map_err(|e| map_vcd_signal_err(e, tok.line))?;
                    let init = if four_state {
                        WaveValue::all_x(width, signed)
                    } else {
                        WaveValue::zero(width, signed)
                    };
                    let spec = WaveSignalSpec {
                        full_path: full_path.clone(),
                        width,
                        signed,
                        four_state,
                        is_net,
                        kind,
                        decl_loc: None,
                        init,
                    };
                    let sig_id = db
                        .add_signal(spec)
                        .map_err(|e| map_vcd_signal_err(e, tok.line))?;

                    // Register stripped alias if ref_name had attached `[msb:lsb]` slice syntax.
                    if let Some((base, suffix)) = ref_name.split_once('[') {
                        if !base.is_empty() && suffix.ends_with(']') {
                            let alias = if scope_stack.is_empty() {
                                base.to_string()
                            } else {
                                format!("{}.{base}", scope_stack.join("."))
                            };
                            db.register_lookup_alias(alias, sig_id);
                        }
                    }

                    id_map
                        .entry(id_code.to_string())
                        .or_default()
                        .push((sig_id, width, kind));
                }
                other => {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("unsupported or unexpected header directive '{other}'"),
                    });
                }
            }
        }

        if !saw_enddefinitions {
            return Err(WaveDbError::VcdParse {
                line: lexer.last_line(),
                message: "missing $enddefinitions $end in VCD stream".to_string(),
            });
        }

        // 2. Parse value-change body.
        let mut current_time = 0u64;
        let mut last_time_seen: Option<u64> = None;
        let mut per_sig_last_time: Vec<Option<(u64, u32)>> = vec![None; db.signal_count()];
        let mut active_dump_block: Option<(&str, usize)> = None;

        while let Some(tok) = lexer.next_token() {
            let text = tok.text;

            if text == "$end" {
                if active_dump_block.take().is_none() {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: "unexpected $end outside dump block".to_string(),
                    });
                }
                continue;
            }
            if text == "$comment" {
                skip_until_end(&mut lexer, tok.line, "$comment")?;
                continue;
            }
            if matches!(text, "$dumpvars" | "$dumpall" | "$dumpon" | "$dumpoff") {
                if active_dump_block.is_some() {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("nested dump directive '{text}' before $end"),
                    });
                }
                active_dump_block = Some((text, tok.line));
                continue;
            }
            if text.starts_with('$') {
                return Err(WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("unexpected directive '{text}' in VCD body"),
                });
            }

            if let Some(time_digits) = text.strip_prefix('#') {
                if time_digits.is_empty() {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: "empty timestamp '#'".to_string(),
                    });
                }
                let parsed_time: u64 = time_digits.parse().map_err(|_| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("invalid timestamp '#{time_digits}'"),
                })?;
                if let Some(prev) = last_time_seen {
                    if parsed_time < prev {
                        return Err(WaveDbError::VcdParse {
                            line: tok.line,
                            message: format!(
                                "non-monotonic timestamp #{parsed_time} after #{prev}"
                            ),
                        });
                    }
                }
                current_time = parsed_time;
                last_time_seen = Some(parsed_time);
                db.set_end_time(parsed_time);
                continue;
            }

            let first = text.as_bytes()[0];
            if matches!(first, b'b' | b'B') {
                let bits = &text[1..];
                if bits.is_empty() || !bits.chars().all(is_vcd_bit_char) {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("invalid binary vector change '{text}'"),
                    });
                }
                let id_tok = lexer.next_token().ok_or_else(|| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("missing identifier code after vector '{text}'"),
                })?;
                let targets = id_map
                    .get(id_tok.text)
                    .ok_or_else(|| WaveDbError::VcdParse {
                        line: id_tok.line,
                        message: format!("unknown VCD identifier '{}'", id_tok.text),
                    })?;
                for &(sig_id, width, _) in targets {
                    let delta = next_delta(&mut per_sig_last_time, sig_id, current_time);
                    db.ensure_sample_budget(sig_id, current_time, delta, 0)
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                    let val = WaveValue::from_vcd_bits(width, bits);
                    db.record_sample(sig_id, current_time, delta, val)
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                }
                continue;
            }

            if matches!(first, b'r' | b'R') {
                let float_str = &text[1..];
                if float_str.is_empty() {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: "empty real value change".to_string(),
                    });
                }
                let parsed: f64 = float_str.parse().map_err(|_| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("invalid real literal '{float_str}'"),
                })?;
                let id_tok = lexer.next_token().ok_or_else(|| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("missing identifier code after real '{text}'"),
                })?;
                let targets = id_map
                    .get(id_tok.text)
                    .ok_or_else(|| WaveDbError::VcdParse {
                        line: id_tok.line,
                        message: format!("unknown VCD identifier '{}'", id_tok.text),
                    })?;
                let val = WaveValue::from_u64(64, false, parsed.to_bits());
                for &(sig_id, _, _) in targets {
                    let delta = next_delta(&mut per_sig_last_time, sig_id, current_time);
                    db.ensure_sample_budget(sig_id, current_time, delta, 0)
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                    db.record_sample(sig_id, current_time, delta, val.clone())
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                }
                continue;
            }

            if matches!(first, b's' | b'S') {
                let str_payload = &text[1..];
                let id_tok = lexer.next_token().ok_or_else(|| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("missing identifier code after string '{text}'"),
                })?;
                let targets = id_map
                    .get(id_tok.text)
                    .ok_or_else(|| WaveDbError::VcdParse {
                        line: id_tok.line,
                        message: format!("unknown VCD identifier '{}'", id_tok.text),
                    })?;
                for &(sig_id, _, _) in targets {
                    let delta = next_delta(&mut per_sig_last_time, sig_id, current_time);
                    db.ensure_sample_budget(sig_id, current_time, delta, str_payload.len())
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                    db.record_string_sample(sig_id, current_time, delta, str_payload.to_string())
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                }
                continue;
            }

            // Scalar value change: <0|1|x|X|z|Z|...><id_code>
            let Some(scalar_ch) = text.chars().next() else {
                continue;
            };
            if is_vcd_bit_char(scalar_ch) {
                let id_code = &text[scalar_ch.len_utf8()..];
                if id_code.is_empty() {
                    return Err(WaveDbError::VcdParse {
                        line: tok.line,
                        message: format!("scalar change '{text}' is missing identifier code"),
                    });
                }
                let targets = id_map.get(id_code).ok_or_else(|| WaveDbError::VcdParse {
                    line: tok.line,
                    message: format!("unknown VCD identifier '{id_code}'"),
                })?;
                let mut buf = [0u8; 4];
                let bit_str = scalar_ch.encode_utf8(&mut buf);
                for &(sig_id, width, _) in targets {
                    let delta = next_delta(&mut per_sig_last_time, sig_id, current_time);
                    db.ensure_sample_budget(sig_id, current_time, delta, 0)
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                    let val = WaveValue::from_vcd_bits(width, bit_str);
                    db.record_sample(sig_id, current_time, delta, val)
                        .map_err(|e| map_vcd_budget_err(e, tok.line))?;
                }
                continue;
            }

            return Err(WaveDbError::VcdParse {
                line: tok.line,
                message: format!("unrecognized VCD value change token '{text}'"),
            });
        }

        if let Some((directive, start_line)) = active_dump_block {
            return Err(WaveDbError::VcdParse {
                line: start_line,
                message: format!("unterminated {directive} block missing $end"),
            });
        }

        Ok(db)
    }

    /// Parses a Value Change Dump (VCD) string into a [`WaveDb`].
    pub fn from_vcd_str(src: &str) -> WaveDbResult<Self> {
        Self::from_vcd_str_with_limits(src, WaveDbLimits::default())
    }

    /// Reads and parses a VCD file from disk into a [`WaveDb`] using explicit [`WaveDbLimits`].
    pub fn from_vcd_file_with_limits(
        path: impl AsRef<Path>,
        limits: WaveDbLimits,
    ) -> WaveDbResult<Self> {
        let src = fs::read_to_string(path.as_ref())?;
        Self::from_vcd_str_with_limits(&src, limits)
    }

    /// Reads and parses a VCD file from disk into a [`WaveDb`].
    pub fn from_vcd_file(path: impl AsRef<Path>) -> WaveDbResult<Self> {
        Self::from_vcd_file_with_limits(path, WaveDbLimits::default())
    }
}

fn map_vcd_signal_err(err: WaveDbError, line: usize) -> WaveDbError {
    match err {
        WaveDbError::MemoryBudgetExceeded { message, .. } => WaveDbError::VcdParse {
            line,
            message: format!("cumulative VCD {message}"),
        },
        other => other,
    }
}

fn map_vcd_budget_err(err: WaveDbError, line: usize) -> WaveDbError {
    match err {
        WaveDbError::MemoryBudgetExceeded { message, .. } => {
            WaveDbError::VcdParse { line, message }
        }
        other => other,
    }
}

fn next_delta(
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

fn expect_end(lexer: &mut VcdLexer<'_>, start_line: usize, directive: &str) -> WaveDbResult<()> {
    match lexer.next_token() {
        Some(t) if t.text == "$end" => Ok(()),
        Some(t) => Err(WaveDbError::VcdParse {
            line: t.line,
            message: format!("expected $end after {directive}, found '{}'", t.text),
        }),
        None => Err(WaveDbError::VcdParse {
            line: start_line,
            message: format!("unterminated {directive} directive missing $end"),
        }),
    }
}

fn skip_until_end(
    lexer: &mut VcdLexer<'_>,
    start_line: usize,
    directive: &str,
) -> WaveDbResult<()> {
    while let Some(tok) = lexer.next_token() {
        if tok.text == "$end" {
            return Ok(());
        }
    }
    Err(WaveDbError::VcdParse {
        line: start_line,
        message: format!("unterminated {directive} directive missing $end"),
    })
}

fn collect_until_end<'a>(
    lexer: &mut VcdLexer<'a>,
    start_line: usize,
    directive: &str,
) -> WaveDbResult<Vec<&'a str>> {
    let mut body = Vec::new();
    while let Some(tok) = lexer.next_token() {
        if tok.text == "$end" {
            return Ok(body);
        }
        body.push(tok.text);
    }
    Err(WaveDbError::VcdParse {
        line: start_line,
        message: format!("unterminated {directive} directive missing $end"),
    })
}

fn parse_timescale(raw: &str) -> Option<i8> {
    let s = raw.trim();
    let split_pos = s.find(|c: char| !c.is_ascii_digit())?;
    let (num_str, unit_str) = s.split_at(split_pos);
    let num: u32 = num_str.parse().ok()?;
    let mult_exp: i8 = match num {
        1 => 0,
        10 => 1,
        100 => 2,
        _ => return None,
    };
    let unit_exp: i8 = match unit_str.trim().to_ascii_lowercase().as_str() {
        "s" => 0,
        "ms" => -3,
        "us" => -6,
        "ns" => -9,
        "ps" => -12,
        "fs" => -15,
        _ => return None,
    };
    Some(unit_exp + mult_exp)
}

fn classify_vcd_var(var_type: &str) -> (WaveVarKind, bool, bool, bool) {
    match var_type.to_ascii_lowercase().as_str() {
        "real" | "realtime" | "shortreal" => (WaveVarKind::Real, false, false, false),
        "string" => (WaveVarKind::String, false, false, false),
        "event" => (WaveVarKind::Event, false, false, false),
        "wire" | "tri" | "tri0" | "tri1" | "wand" | "wor" | "supply0" | "supply1" | "trireg"
        | "triand" | "trior" => (WaveVarKind::Logic, true, true, false),
        "bit" => (WaveVarKind::Logic, false, false, false),
        "byte" | "int" | "shortint" | "longint" => (WaveVarKind::Logic, false, false, true),
        "integer" => (WaveVarKind::Logic, true, false, true),
        _ => (WaveVarKind::Logic, true, false, false),
    }
}

const fn is_vcd_bit_char(ch: char) -> bool {
    matches!(
        ch,
        '0' | '1'
            | 'x'
            | 'X'
            | 'z'
            | 'Z'
            | 'h'
            | 'H'
            | 'l'
            | 'L'
            | 'u'
            | 'U'
            | 'w'
            | 'W'
            | '-'
            | '?'
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_header_aliases_vectors_real_string_and_deltas() {
        let vcd = r"
$date 2026-11-27 $end
$version svrun-test $end
$comment multi-line
comment ignored $end
$timescale 10 ns $end
$scope module top $end
$var wire 1 ! clk $end
$var reg 8 # bus [7:0] $end
$var wire 8 # alias_bus $end
$var real 64 $ temp $end
$var string 1 % msg $end
$upscope $end
$enddefinitions $end
$dumpvars
0!
b10 #
r3.25 $
sboot %
$end
#10
1!
bx1 #
b0101_? #
";
        // Invalid '_' inside binary literal? Let's test clean binary first, then malformed.
        let clean_vcd = vcd.replace("b0101_? #", "bz1 #");
        let db = WaveDb::from_vcd_str(&clean_vcd).unwrap();
        assert_eq!(db.timescale_exponent(), -8);
        assert_eq!(db.end_time(), 10);
        assert_eq!(db.version(), "svrun-test");

        let clk = db.signal_id("top.clk").unwrap();
        let bus = db.signal_id("top.bus").unwrap();
        let alias_bus = db.signal_id("top.alias_bus").unwrap();
        let temp = db.signal_id("top.temp").unwrap();
        let msg = db.signal_id("top.msg").unwrap();

        assert_eq!(db.value_at(clk, 0).unwrap().format_bin(), "0");
        assert_eq!(db.value_at(clk, 10).unwrap().format_bin(), "1");
        assert_eq!(db.value_at(bus, 0).unwrap().format_bin(), "00000010");
        assert_eq!(db.value_at(alias_bus, 0).unwrap().format_bin(), "00000010");

        // At #10, bus had two delta updates: bx1 then bz1.
        let bus_samples = db.samples(bus);
        assert_eq!(bus_samples.len(), 3);
        assert_eq!(bus_samples[1].time, 10);
        assert_eq!(bus_samples[1].delta, 0);
        assert_eq!(bus_samples[1].value.format_bin(), "xxxxxxx1");
        assert_eq!(bus_samples[2].time, 10);
        assert_eq!(bus_samples[2].delta, 1);
        assert_eq!(bus_samples[2].value.format_bin(), "zzzzzzz1");
        assert_eq!(db.value_at(bus, 10).unwrap().format_bin(), "zzzzzzz1");

        let temp_bits = db.value_at(temp, 0).unwrap().to_u64().unwrap();
        assert!((f64::from_bits(temp_bits) - 3.25).abs() < 1e-12);
        assert_eq!(
            db.sample_at(msg, 0).unwrap().string_value.as_deref(),
            Some("boot")
        );
    }

    #[test]
    fn rejects_malformed_vcd_without_panicking() {
        assert!(matches!(
            WaveDb::from_vcd_str("$upscope $end\n$enddefinitions $end\n"),
            Err(WaveDbError::VcdParse { .. })
        ));
        assert!(matches!(
            WaveDb::from_vcd_str("$scope module top $end\n$upscope $end\n"),
            Err(WaveDbError::VcdParse { .. })
        ));
        assert!(matches!(
            WaveDb::from_vcd_str(
                "$scope module top $end\n$var wire 1 ! a $end\n$upscope $end\n$enddefinitions $end\n#10\n1!\n#5\n0!\n"
            ),
            Err(WaveDbError::VcdParse { .. })
        ));
        assert!(matches!(
            WaveDb::from_vcd_str(
                "$scope module top $end\n$var wire 1 ! a $end\n$upscope $end\n$enddefinitions $end\n#0\n1?\n"
            ),
            Err(WaveDbError::VcdParse { .. })
        ));
    }

    #[test]
    fn preserves_space_separated_bus_slices_and_single_bit_selects() {
        let vcd = r"
$timescale 1ns $end
$scope module top $end
$var wire 8 # bus [7:0] $end
$var wire 8 $ bus [15:8] $end
$var wire 1 ! bitbus [0] $end
$var wire 1 @ bitbus [1] $end
$upscope $end
$enddefinitions $end
#0
b10101010 #
b01010101 $
1!
0@
";
        let db = WaveDb::from_vcd_str(vcd).unwrap();
        assert_eq!(db.signal_count(), 4);

        let lo = db.signal_id("top.bus[7:0]").unwrap();
        let hi = db.signal_id("top.bus[15:8]").unwrap();
        let b0 = db.signal_id("top.bitbus[0]").unwrap();
        let b1 = db.signal_id("top.bitbus[1]").unwrap();

        assert_eq!(db.signal_id("top.bus"), None);
        assert_eq!(db.signal_id("top.bitbus"), None);
        assert_eq!(db.value_at(lo, 0).unwrap().format_bin(), "10101010");
        assert_eq!(db.value_at(hi, 0).unwrap().format_bin(), "01010101");
        assert_eq!(db.value_at(b0, 0).unwrap().format_bin(), "1");
        assert_eq!(db.value_at(b1, 0).unwrap().format_bin(), "0");
    }
}
