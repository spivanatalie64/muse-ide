//! Tiny JSON parser for incoming terminal messages. std only, on purpose.
//! The only input is our own page's `termSend({type: ...})` JSON, so this
//! covers the full grammar but stays small: no serialiser, no pretty printing.

#[derive(Debug, Clone)]
pub enum JVal {
    Null,
    Bool(bool),
    Num(f64),
    Str(String),
    Arr(Vec<JVal>),
    Obj(Vec<(String, JVal)>),
}

impl JVal {
    pub fn get(&self, key: &str) -> Option<&JVal> {
        if let JVal::Obj(items) = self {
            // Last duplicate wins, same as Python dict(json.loads(...)).
            items.iter().rev().find(|(k, _)| k == key).map(|(_, v)| v)
        } else {
            None
        }
    }

    pub fn as_str(&self) -> Option<&str> {
        match self {
            JVal::Str(s) => Some(s),
            _ => None,
        }
    }

    /// Python's str(value): strings as-is, numbers/booleans as text, None as
    /// "None". Only `input.data` ever goes through this.
    pub fn to_py_str(&self) -> String {
        match self {
            JVal::Str(s) => s.clone(),
            JVal::Null => "None".to_string(),
            JVal::Bool(b) => if *b { "True" } else { "False" }.to_string(),
            JVal::Num(n) => {
                if *n == (*n as i64) as f64 {
                    format!("{}", *n as i64)
                } else {
                    format!("{}", n)
                }
            }
            JVal::Arr(_) | JVal::Obj(_) => {
                // str(dict) isn't worth reproducing; nothing sends it.
                String::new()
            }
        }
    }

    pub fn as_i64(&self) -> Option<i64> {
        match self {
            JVal::Num(n) => Some(*n as i64),
            JVal::Str(s) => s.trim().parse::<i64>().ok(),
            JVal::Bool(b) => Some(if *b { 1 } else { 0 }),
            _ => None,
        }
    }
}

struct P<'a> {
    b: &'a [u8],
    i: usize,
    depth: usize,
}

pub fn parse(s: &str) -> Result<JVal, ()> {
    let mut p = P { b: s.as_bytes(), i: 0, depth: 0 };
    p.ws();
    let v = p.value()?;
    p.ws();
    if p.i != p.b.len() {
        return Err(());
    }
    Ok(v)
}

impl<'a> P<'a> {
    fn ws(&mut self) {
        while self.i < self.b.len() {
            match self.b[self.i] {
                b' ' | b'\t' | b'\n' | b'\r' => self.i += 1,
                _ => break,
            }
        }
    }

    fn value(&mut self) -> Result<JVal, ()> {
        self.depth += 1;
        if self.depth > 100 {
            return Err(());
        }
        self.ws();
        if self.i >= self.b.len() {
            return Err(());
        }
        let r = match self.b[self.i] {
            b'{' => self.obj(),
            b'[' => self.arr(),
            b'"' => self.string().map(JVal::Str),
            b't' => self.lit(b"true", JVal::Bool(true)),
            b'f' => self.lit(b"false", JVal::Bool(false)),
            b'n' => self.lit(b"null", JVal::Null),
            b'-' | b'0'..=b'9' => self.num(),
            _ => Err(()),
        };
        self.depth -= 1;
        r
    }

    fn lit(&mut self, want: &[u8], v: JVal) -> Result<JVal, ()> {
        if self.b.len() - self.i >= want.len() && &self.b[self.i..self.i + want.len()] == want {
            self.i += want.len();
            Ok(v)
        } else {
            Err(())
        }
    }

    fn num(&mut self) -> Result<JVal, ()> {
        let start = self.i;
        if self.i < self.b.len() && self.b[self.i] == b'-' {
            self.i += 1;
        }
        while self.i < self.b.len() && (self.b[self.i].is_ascii_digit() || matches!(self.b[self.i], b'.' | b'e' | b'E' | b'+' | b'-')) {
            self.i += 1;
        }
        let s = std::str::from_utf8(&self.b[start..self.i]).map_err(|_| ())?;
        s.parse::<f64>().map(JVal::Num).map_err(|_| ())
    }

    fn string(&mut self) -> Result<String, ()> {
        if self.b[self.i] != b'"' {
            return Err(());
        }
        self.i += 1;
        let mut out = String::new();
        while self.i < self.b.len() {
            let c = self.b[self.i];
            self.i += 1;
            if c == b'"' {
                return Ok(out);
            }
            if c != b'\\' {
                // Copy UTF-8 runs as-is; a multi-byte char's continuation bytes
                // never collide with '"' or '\', so byte-wise push is safe.
                if c < 0x80 {
                    out.push(c as char);
                } else {
                    let start = self.i - 1;
                    let mut end = self.i;
                    while end < self.b.len() && (self.b[end] & 0xC0) == 0x80 {
                        end += 1;
                    }
                    match std::str::from_utf8(&self.b[start..end]) {
                        Ok(s) => out.push_str(s),
                        Err(_) => out.push('\u{FFFD}'),
                    }
                    self.i = end;
                }
                continue;
            }
            if self.i >= self.b.len() {
                return Err(());
            }
            let e = self.b[self.i];
            self.i += 1;
            match e {
                b'"' => out.push('"'),
                b'\\' => out.push('\\'),
                b'/' => out.push('/'),
                b'b' => out.push('\u{8}'),
                b'f' => out.push('\u{c}'),
                b'n' => out.push('\n'),
                b'r' => out.push('\r'),
                b't' => out.push('\t'),
                b'u' => {
                    let cp = self.hex4()?;
                    if (0xD800..=0xDBFF).contains(&cp)
                        && self.i + 2 <= self.b.len()
                        && self.b[self.i] == b'\\'
                        && self.b[self.i + 1] == b'u'
                    {
                        let save = self.i;
                        self.i += 2;
                        match self.hex4() {
                            Ok(lo) if (0xDC00..=0xDFFF).contains(&lo) => {
                                let c = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                                out.push(char::from_u32(c).unwrap_or('\u{FFFD}'));
                            }
                            _ => {
                                self.i = save;
                                out.push('\u{FFFD}');
                            }
                        }
                    } else {
                        out.push(char::from_u32(cp).unwrap_or('\u{FFFD}'));
                    }
                }
                _ => return Err(()),
            }
        }
        Err(())
    }

    fn hex4(&mut self) -> Result<u32, ()> {
        if self.i + 4 > self.b.len() {
            return Err(());
        }
        let mut v = 0u32;
        for _ in 0..4 {
            let c = self.b[self.i];
            let h = match c {
                b'0'..=b'9' => c - b'0',
                b'a'..=b'f' => c - b'a' + 10,
                b'A'..=b'F' => c - b'A' + 10,
                _ => return Err(()),
            };
            v = (v << 4) | h as u32;
            self.i += 1;
        }
        Ok(v)
    }

    fn obj(&mut self) -> Result<JVal, ()> {
        self.i += 1; // {
        let mut items = Vec::new();
        self.ws();
        if self.i < self.b.len() && self.b[self.i] == b'}' {
            self.i += 1;
            return Ok(JVal::Obj(items));
        }
        loop {
            self.ws();
            let k = self.string()?;
            self.ws();
            if self.i >= self.b.len() || self.b[self.i] != b':' {
                return Err(());
            }
            self.i += 1;
            let v = self.value()?;
            items.push((k, v));
            self.ws();
            if self.i >= self.b.len() {
                return Err(());
            }
            match self.b[self.i] {
                b',' => self.i += 1,
                b'}' => {
                    self.i += 1;
                    return Ok(JVal::Obj(items));
                }
                _ => return Err(()),
            }
        }
    }

    fn arr(&mut self) -> Result<JVal, ()> {
        self.i += 1; // [
        let mut items = Vec::new();
        self.ws();
        if self.i < self.b.len() && self.b[self.i] == b']' {
            self.i += 1;
            return Ok(JVal::Arr(items));
        }
        loop {
            let v = self.value()?;
            items.push(v);
            self.ws();
            if self.i >= self.b.len() {
                return Err(());
            }
            match self.b[self.i] {
                b',' => self.i += 1,
                b']' => {
                    self.i += 1;
                    return Ok(JVal::Arr(items));
                }
                _ => return Err(()),
            }
        }
    }
}
