// payload_crypt: encrypt the kit the launcher carries.
//
//   cargo run --release --bin payload_crypt -- keygen <key file>
//   cargo run --release --bin payload_crypt -- encrypt <in> <out> --version <build> --key <file>
//   cargo run --release --bin payload_crypt -- decrypt <in> <out> --key <file>
//   cargo run --release --bin payload_crypt -- inspect <in>
//
// Container, AES-256-GCM:
//
//   "PSA1" | u16 big-endian version length | version bytes | 12-byte nonce | ciphertext+tag
//
// The version is authenticated data: an asset built for one build will not
// authenticate against another. Not written to stdout is the key; it lives in a file
// the build generates and never commits.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use aes_gcm::aead::{Aead, KeyInit, Payload};
use aes_gcm::{Aes256Gcm, Nonce};

const MAGIC: [u8; 4] = *b"PSA1";
const NONCE_LEN: usize = 12;
const TAG_LEN: usize = 16;
const MAX_VERSION: usize = 128;

fn usage() -> ExitCode {
   eprintln!("usage: payload_crypt keygen|encrypt|decrypt|inspect ...");
   ExitCode::from(2)
}

fn read_key(path: &Path) -> Result<[u8; 32], String> {
   let text = fs::read_to_string(path).map_err(|error| format!("key file: {error}"))?;
   let text = text.trim();

   let bytes: Vec<u8> = (0..text.len() / 2)
      .map(|at| u8::from_str_radix(&text[at * 2..at * 2 + 2], 16))
      .collect::<Result<_, _>>()
      .map_err(|_| "key file is not hex".to_string())?;

   bytes
      .try_into()
      .map_err(|_| "key must be 32 bytes".to_string())
}

fn keygen(path: &Path) -> Result<(), String> {
   if path.exists() {
      return Err("key file already exists; refusing to overwrite".into());
   }
   if let Some(parent) = path.parent() {
      fs::create_dir_all(parent).map_err(|error| error.to_string())?;
   }

   // 32 bytes from the OS. No RNG crate: the platform's own source is enough for a
   // build-time key, and a predictable one would be worse than none.
   let mut key = [0u8; 32];
   let mut filled = 0;
   while filled < key.len() {
      let chunk = random_bytes(key.len() - filled)?;
      key[filled..filled + chunk.len()].copy_from_slice(&chunk);
      filled += chunk.len();
   }

   let hex: String = key.iter().map(|byte| format!("{byte:02x}")).collect();
   fs::write(path, hex).map_err(|error| error.to_string())?;
   println!("wrote {path:?}; do not commit or ship this file");
   Ok(())
}

#[cfg(windows)]
fn random_bytes(count: usize) -> Result<Vec<u8>, String> {
   use std::ptr;

   #[link(name = "advapi32")]
   extern "system" {
      fn SystemFunction036(buffer: *mut u8, length: u32) -> u8;
   }

   let mut buffer = vec![0u8; count];
   let ok = unsafe { SystemFunction036(buffer.as_mut_ptr(), count as u32) };
   if ok == 0 {
      return Err("the system random source refused".into());
   }
   let _ = ptr::null::<u8>();
   Ok(buffer)
}

fn container(version: &str, nonce: &[u8], ciphertext: &[u8]) -> Vec<u8> {
   let mut out = Vec::with_capacity(6 + version.len() + NONCE_LEN + ciphertext.len());
   out.extend_from_slice(&MAGIC);
   out.extend_from_slice(&(version.len() as u16).to_be_bytes());
   out.extend_from_slice(version.as_bytes());
   out.extend_from_slice(nonce);
   out.extend_from_slice(ciphertext);
   out
}

fn parse(blob: &[u8]) -> Result<(String, Vec<u8>, Vec<u8>, Vec<u8>), String> {
   if blob.len() < 6 + NONCE_LEN + TAG_LEN || blob[..4] != MAGIC {
      return Err("not a PrismShade payload container".into());
   }
   let length = u16::from_be_bytes([blob[4], blob[5]]) as usize;
   if length == 0 || length > MAX_VERSION {
      return Err("bad version length".into());
   }
   let version_end = 6 + length;
   if blob.len() < version_end + NONCE_LEN + TAG_LEN {
      return Err("container is truncated".into());
   }

   let version = String::from_utf8(blob[6..version_end].to_vec()).map_err(|_| "bad version".to_string())?;
   let aad = blob[..version_end].to_vec();
   let nonce = blob[version_end..version_end + NONCE_LEN].to_vec();
   let ciphertext = blob[version_end + NONCE_LEN..].to_vec();

   Ok((version, aad, nonce, ciphertext))
}

fn encrypt(source: &Path, out: &Path, version: &str, key_path: &Path) -> Result<(), String> {
   let key = read_key(key_path)?;
   let plaintext = fs::read(source).map_err(|error| error.to_string())?;
   if out.exists() {
      return Err("output exists; refusing to overwrite".into());
   }

   let mut nonce = [0u8; NONCE_LEN];
   let random = random_bytes(NONCE_LEN)?;
   nonce.copy_from_slice(&random);

   let cipher = Aes256Gcm::new_from_slice(&key).map_err(|_| "bad key".to_string())?;
   let mut aad = Vec::new();
   aad.extend_from_slice(&MAGIC);
   aad.extend_from_slice(&(version.len() as u16).to_be_bytes());
   aad.extend_from_slice(version.as_bytes());

   let ciphertext = cipher
      .encrypt(Nonce::from_slice(&nonce), Payload { msg: &plaintext, aad: &aad })
      .map_err(|_| "encryption failed".to_string())?;

   let blob = container(version, &nonce, &ciphertext);
   fs::write(out, &blob).map_err(|error| error.to_string())?;
   println!("encrypted {} bytes for {} -> {:?}", plaintext.len(), version, out);
   Ok(())
}

fn decrypt(source: &Path, out: &Path, key_path: &Path, expected: Option<&str>) -> Result<(), String> {
   let key = read_key(key_path)?;
   let blob = fs::read(source).map_err(|error| error.to_string())?;
   let (version, aad, nonce, ciphertext) = parse(&blob)?;

   if let Some(want) = expected {
      if want != version {
         return Err(format!("version mismatch: payload {version}, expected {want}"));
      }
   }

   let cipher = Aes256Gcm::new_from_slice(&key).map_err(|_| "bad key".to_string())?;
   let plaintext = cipher
      .decrypt(Nonce::from_slice(&nonce), Payload { msg: &ciphertext, aad: &aad })
      .map_err(|_| "authentication failed: wrong key or modified payload".to_string())?;

   fs::write(out, &plaintext).map_err(|error| error.to_string())?;
   println!("decrypted {} bytes for {} -> {:?}", plaintext.len(), version, out);
   Ok(())
}

fn inspect(source: &Path) -> Result<(), String> {
   let blob = fs::read(source).map_err(|error| error.to_string())?;
   let (version, _, _, ciphertext) = parse(&blob)?;
   println!("PSA1 | version {version} | {} encrypted bytes (includes tag)", ciphertext.len());
   Ok(())
}

fn parse_flags(args: &[String]) -> (Vec<String>, Option<PathBuf>, Option<String>) {
   let mut positional = Vec::new();
   let mut key = None;
   let mut version = None;
   let mut at = 0;

   while at < args.len() {
      match args[at].as_str() {
         "--key" if at + 1 < args.len() => {
            key = Some(PathBuf::from(&args[at + 1]));
            at += 2;
         }
         "--version" if at + 1 < args.len() => {
            version = Some(args[at + 1].clone());
            at += 2;
         }
         other => {
            positional.push(other.to_string());
            at += 1;
         }
      }
   }

   (positional, key, version)
}

fn main() -> ExitCode {
   let args: Vec<String> = std::env::args().skip(1).collect();
   let Some(command) = args.first().cloned() else {
      return usage();
   };
   let (positional, key, version) = parse_flags(&args[1..]);

   let result = match command.as_str() {
      "keygen" if positional.len() == 1 => keygen(Path::new(&positional[0])),
      "encrypt" if positional.len() == 2 => match (key, version) {
         (Some(key), Some(version)) => encrypt(
            Path::new(&positional[0]),
            Path::new(&positional[1]),
            &version,
            &key,
         ),
         _ => return usage(),
      },
      "decrypt" if positional.len() == 2 => match key {
         Some(key) => decrypt(
            Path::new(&positional[0]),
            Path::new(&positional[1]),
            &key,
            version.as_deref(),
         ),
         None => return usage(),
      },
      "inspect" if positional.len() == 1 => inspect(Path::new(&positional[0])),
      _ => return usage(),
   };

   match result {
      Ok(()) => ExitCode::SUCCESS,
      Err(error) => {
         eprintln!("error: {error}");
         ExitCode::from(1)
      }
   }
}
