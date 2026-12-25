//! Client for the standalone Fplus T800 modem daemon (`fplus-t800-modemd`).
//! Line protocol on a Unix socket: `<verb> [args...]\n`; reply is `ok\n`
//! (body) `\n` or `err <code> <msg>\n`.

use std::io::{Read, Write};
use std::os::unix::net::UnixStream;

pub const DEFAULT_SOCKET: &str = "/run/fplus-t800-modem.sock";

pub fn socket_path() -> String {
    std::env::var("FPLUS_T800_MODEM_SOCKET").unwrap_or_else(|_| DEFAULT_SOCKET.to_string())
}

/// Parse the daemon's line protocol response.
pub fn parse_response(raw: &str) -> Result<String, String> {
    let mut lines = raw.lines();
    let first = lines.next().ok_or_else(|| "1 empty response".to_string())?;
    if first == "ok" {
        let mut body = Vec::new();
        for line in lines {
            if line.is_empty() {
                break;
            }
            body.push(line);
        }
        return Ok(body.join("\n"));
    }
    if let Some(rest) = first.strip_prefix("err ") {
        return Err(rest.to_string());
    }
    Err(format!("1 malformed response: {first}"))
}

/// Send a request to `modemd` and return its body or `"<code> <message>"`.
pub fn cmd(verb: &str) -> Result<String, String> {
    let mut stream = UnixStream::connect(socket_path())
        .map_err(|e| format!("1 connect: {e}"))?;
    let _ = stream.set_read_timeout(Some(std::time::Duration::from_secs(120)));
    let _ = stream.set_write_timeout(Some(std::time::Duration::from_secs(10)));
    stream
        .write_all(verb.as_bytes())
        .and_then(|_| stream.write_all(b"\n"))
        .map_err(|e| format!("1 write: {e}"))?;
    let mut raw = String::new();
    stream
        .read_to_string(&mut raw)
        .map_err(|e| format!("1 read: {e}"))?;
    parse_response(&raw)
}

#[cfg(test)]
mod tests {
    #[test]
    fn parses_ok_and_err() {
        assert_eq!(super::parse_response("ok\nsim=ready\n\n"), Ok("sim=ready".into()));
        assert_eq!(super::parse_response("ok\n\n"), Ok(String::new()));
        assert_eq!(
            super::parse_response("err 2 unknown command\n\n"),
            Err("2 unknown command".into())
        );
        assert!(super::parse_response("").is_err());
    }
}
