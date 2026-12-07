// Runs an executable straight out of the launcher's payload, in memory.
//
// The kit's own exes (the overlay and the controller) are what this is for: the
// only files that may land on disk are the client stub and ReShade's install, so
// these are mapped here instead - image sections, relocations, imports, TLS - and
// their entry point is called on a thread of this process.

use std::ffi::{c_void, CString};


use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryA};
use windows_sys::Win32::System::Memory::{
    VirtualAlloc, VirtualProtect, MEM_COMMIT, MEM_RESERVE, PAGE_EXECUTE_READ, PAGE_READONLY,
    PAGE_READWRITE,
};

const IMAGE_SCN_MEM_EXECUTE: u32 = 0x2000_0000;
const IMAGE_SCN_MEM_WRITE: u32 = 0x8000_0000;


fn u16_at(bytes: &[u8], at: usize) -> u16 {
    u16::from_le_bytes([bytes[at], bytes[at + 1]])
}

fn u32_at(bytes: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([bytes[at], bytes[at + 1], bytes[at + 2], bytes[at + 3]])
}

fn u64_at(bytes: &[u8], at: usize) -> u64 {
    let mut word = [0u8; 8];
    word.copy_from_slice(&bytes[at..at + 8]);
    u64::from_le_bytes(word)
}

// Reads `name` out of the payload zip carried by this executable.
pub fn payload_file(name: &str) -> Option<Vec<u8>> {
    let bytes = crate::payload::payload_bytes()?;
    let mut archive = zip::ZipArchive::new(std::io::Cursor::new(bytes)).ok()?;
    let mut entry = archive.by_name(name).ok()?;
    let mut out = Vec::with_capacity(entry.size() as usize);
    std::io::Read::read_to_end(&mut entry, &mut out).ok()?;
    Some(out)
}


unsafe fn map_and_run(bytes: Vec<u8>, name: &str, arguments: &[String]) -> Result<(), String> {
    if bytes.len() < 0x200 || &bytes[0..2] != b"MZ" {
        return Err("not a PE image".into());
    }
    let nt = u32_at(&bytes, 0x3C) as usize;
    if &bytes[nt..nt + 4] != b"PE\0\0" {
        return Err("no PE signature".into());
    }
    let optional = nt + 24;
    if u16_at(&bytes, optional) != 0x20B {
        return Err("not a 64-bit image".into());
    }
    let entry_rva = u32_at(&bytes, optional + 16) as usize;
    let image_base = u64_at(&bytes, optional + 24);
    let size_of_image = u32_at(&bytes, optional + 56) as usize;
    let size_of_headers = u32_at(&bytes, optional + 60) as usize;
    let section_count = u16_at(&bytes, nt + 6) as usize;
    let size_of_optional = u16_at(&bytes, nt + 20) as usize;
    let directory = |index: usize| -> (u32, u32) {
        let at = optional + 112 + index * 8;
        (u32_at(&bytes, at), u32_at(&bytes, at + 4))
    };

    let mut mapped = VirtualAlloc(
        image_base as *const c_void,
        size_of_image,
        MEM_RESERVE | MEM_COMMIT,
        PAGE_READWRITE,
    );
    if mapped.is_null() {
        mapped = VirtualAlloc(std::ptr::null(), size_of_image, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    }
    if mapped.is_null() {
        return Err("could not reserve the image".into());
    }
    let base = mapped as usize;
    std::ptr::copy_nonoverlapping(bytes.as_ptr(), mapped as *mut u8, size_of_headers);

    let sections = optional + size_of_optional;
    // RVA to file offset: a section's raw data is not required to start at its
    // virtual address, and every directory below is addressed by RVA.
    let mut layout: Vec<(usize, usize, usize, usize)> = Vec::new();
    for index in 0..section_count {
        let at = sections + index * 40;
        layout.push((
            u32_at(&bytes, at + 12) as usize,
            u32_at(&bytes, at + 8) as usize,
            u32_at(&bytes, at + 20) as usize,
            u32_at(&bytes, at + 16) as usize,
        ));
    }
    let to_offset = |rva: usize, length: usize| -> Option<usize> {
        for (virtual_address, virtual_size, raw_pointer, raw_size) in &layout {
            let span = (*virtual_size).max(*raw_size);
            if rva >= *virtual_address && rva + length <= virtual_address + span {
                return Some(raw_pointer + (rva - virtual_address));
            }
        }
        None
    };
    for index in 0..section_count {
        let at = sections + index * 40;
        let virtual_size = u32_at(&bytes, at + 8) as usize;
        let virtual_address = u32_at(&bytes, at + 12) as usize;
        let raw_size = u32_at(&bytes, at + 16) as usize;
        let raw_pointer = u32_at(&bytes, at + 20) as usize;
        let length = virtual_size.min(raw_size);
        if length != 0
            && raw_pointer + length <= bytes.len()
            && virtual_address + length <= size_of_image
        {
            std::ptr::copy_nonoverlapping(
                bytes[raw_pointer..raw_pointer + length].as_ptr(),
                (mapped as *mut u8).add(virtual_address),
                length,
            );
        }
    }

    // Relocations, when the image did not get its preferred base.
    let delta = base as u64 - image_base;
    let (reloc_rva, reloc_size) = directory(5);
    if delta != 0 && reloc_rva != 0 {
        let mut at = to_offset(reloc_rva as usize, 8).unwrap_or(reloc_rva as usize);
        let end = at + reloc_size as usize;
        while at + 8 <= end && at + 8 <= bytes.len() {
            let block_va = u32_at(&bytes, at) as usize;
            let block_size = u32_at(&bytes, at + 4) as usize;
            if block_size < 8 {
                break;
            }
            for entry in (at + 8..at + block_size).step_by(2) {
                if entry + 2 > bytes.len() {
                    break;
                }
                let word = u16_at(&bytes, entry);
                let kind = word >> 12;
                let offset = (word & 0xFFF) as usize;
                if kind == 10 {
                    let target = (mapped as *mut u8).add(block_va + offset);
                    let value = (target as *const u64).read_unaligned().wrapping_add(delta);
                    (target as *mut u64).write_unaligned(value);
                }
            }
            at += block_size;
        }
    }

    // Imports.
    let (import_rva, _) = directory(1);
    if import_rva != 0 {
        let mut at = to_offset(import_rva as usize, 20).unwrap_or(import_rva as usize);
        loop {
            if at + 20 > bytes.len() {
                break;
            }
            let original_thunk = u32_at(&bytes, at) as usize;
            let name_rva = u32_at(&bytes, at + 12) as usize;
            let first_thunk = u32_at(&bytes, at + 16) as usize;
            if name_rva == 0 || first_thunk == 0 {
                break;
            }
            let name_start = to_offset(name_rva, 1).unwrap_or(name_rva);
            let mut name_end = name_start;
            while name_end < bytes.len() && bytes[name_end] != 0 {
                name_end += 1;
            }
            let library = CString::new(&bytes[name_start..name_end])
                .map_err(|_| "bad import name".to_string())?;
            let module = LoadLibraryA(library.as_ptr() as *const u8);
            if module.is_null() {
                return Err(format!("missing dependency {}", library.to_string_lossy()));
            }
            let mut thunk = if original_thunk != 0 { original_thunk } else { first_thunk };
            let mut target = first_thunk;
            loop {
                let thunk_offset = to_offset(thunk, 8)
                    .ok_or_else(|| format!("thunk outside the image in {}", library.to_string_lossy()))?;
                let word = u64_at(&bytes, thunk_offset);
                if word == 0 {
                    break;
                }
                let resolved = if word & 0x8000_0000_0000_0000 != 0 {
                    GetProcAddress(module, (word & 0xFFFF) as usize as *const u8)
                } else {
                    let hint_rva = (word & 0x7FFF_FFFF) as usize;
                    let hint = to_offset(hint_rva, 2).unwrap_or(hint_rva);
                    if hint + 2 >= bytes.len() {
                        return Err(format!(
                            "import outside the image in {}: thunk=0x{:x} word=0x{:x}",
                            library.to_string_lossy(),
                            thunk,
                            word
                        ));
                    }
                    let mut symbol_end = hint + 2;
                    while symbol_end < bytes.len() && bytes[symbol_end] != 0 {
                        symbol_end += 1;
                    }
                    GetProcAddress(module, bytes[hint + 2..symbol_end].as_ptr())
                };
                let resolved = resolved.ok_or_else(|| "unresolved import".to_string())?;
                let slot = (mapped as *mut u8).add(target) as *mut usize;
                *slot = resolved as usize;
                thunk += 8;
                target += 8;
            }
            at += 20;
        }
    }

    // TLS callbacks run before the entry point.
    let (tls_rva, _) = directory(9);
    if tls_rva != 0 {
        let tls_at = to_offset(tls_rva as usize, 40).unwrap_or(tls_rva as usize);
        let callbacks_va = u64_at(&bytes, tls_at + 24);
        if callbacks_va != 0 {
            let callbacks = (callbacks_va.wrapping_sub(image_base).wrapping_add(base as u64))
                as *const u64;
            let mut index = 0;
            loop {
                let callback = *callbacks.add(index);
                if callback == 0 {
                    break;
                }
                let function: extern "system" fn(*mut c_void, u32, *mut c_void) =
                    std::mem::transmute(callback as usize);
                function(mapped, 1 /* DLL_PROCESS_ATTACH */, std::ptr::null_mut());
                index += 1;
            }
        }
    }

    for index in 0..section_count {
        let at = sections + index * 40;
        let virtual_size = u32_at(&bytes, at + 8) as usize;
        let virtual_address = u32_at(&bytes, at + 12) as usize;
        let characteristics = u32_at(&bytes, at + 36);
        let executable = characteristics & IMAGE_SCN_MEM_EXECUTE != 0;
        let writable = characteristics & IMAGE_SCN_MEM_WRITE != 0;
        let protection = if executable {
            PAGE_EXECUTE_READ
        } else if writable {
            PAGE_READWRITE
        } else {
            PAGE_READONLY
        };
        if virtual_size != 0 {
            let mut old = 0u32;
            VirtualProtect(
                (mapped as *mut u8).add(virtual_address) as *const c_void,
                virtual_size,
                protection,
                &mut old,
            );
        }
    }
    let mut old = 0u32;
    VirtualProtect(mapped, size_of_headers.max(1), PAGE_READONLY, &mut old);

    // The entry runs on its own thread and the caller waits: an overlay entry
    // never returns (message loop), and a returning one still finishes cleanly.
    // Arguments are handed to the hosted image through its exported globals,
    // and its real entry point is called so the C runtime initialises first -
    // calling the program's main directly skips that, and the api wrappers'
    // function-local statics then never resolve.
    let entry = (mapped as usize).wrapping_add(entry_rva);
    let argument_count = export_address(mapped as usize, &bytes, &directory, &to_offset, "gHostArgumentCount");
    let argument_array = export_address(mapped as usize, &bytes, &directory, &to_offset, "gHostArguments");
    let mut wide: Vec<Vec<u16>> = Vec::new();
    // usize rather than raw pointers so the pair can move into the entry thread.
    let mut pointers: Vec<usize> = Vec::new();
    if let (Some(count_at), Some(array_at)) = (argument_count, argument_array) {
        wide = std::iter::once(name.to_string())
            .chain(arguments.iter().cloned())
            .map(|argument| argument.encode_utf16().chain(std::iter::once(0)).collect())
            .collect();
        pointers = wide.iter().map(|argument| argument.as_ptr() as usize).collect();
        pointers.push(0);
        let count_slot = count_at as *mut u32;
        *count_slot = (pointers.len() - 1) as u32;
        // gHostArguments is a wchar_t**: its address is wchar_t***.
        type WidePtrPtr = *mut *mut u16;
        let array_slot = array_at as *mut WidePtrPtr;
        *array_slot = pointers.as_mut_ptr() as WidePtrPtr;
    }
    std::thread::spawn(move || {
        let function: extern "system" fn() -> i32 = std::mem::transmute(entry);
        function();
        drop(wide);
        drop(pointers);
    })
    .join()
    .map_err(|_| "the hosted image panicked".to_string())?;
    Ok(())
}

// Finds an export by name in the image being mapped.
fn export_address(
    mapped: usize,
    bytes: &[u8],
    directory: &dyn Fn(usize) -> (u32, u32),
    to_offset: &dyn Fn(usize, usize) -> Option<usize>,
    name: &str,
) -> Option<usize> {
    let (export_rva, _) = directory(0);
    if export_rva == 0 {
        return None;
    }
    let at = to_offset(export_rva as usize, 40)?;
    let name_count = u32_at(bytes, at + 24) as usize;
    let names = u32_at(bytes, at + 32) as usize;
    let ordinals = u32_at(bytes, at + 36) as usize;
    let functions = u32_at(bytes, at + 28) as usize;
    let names_at = to_offset(names, name_count * 4)?;
    let ordinals_at = to_offset(ordinals, name_count * 2)?;
    let functions_at = to_offset(functions, 4)?;
    for index in 0..name_count {
        let name_rva = u32_at(bytes, names_at + index * 4) as usize;
        let Some(name_at) = to_offset(name_rva, 1) else { continue };
        let mut end = name_at;
        while end < bytes.len() && bytes[end] != 0 {
            end += 1;
        }
        if &bytes[name_at..end] != name.as_bytes() {
            continue;
        }
        let ordinal = u16_at(bytes, ordinals_at + index * 2) as usize;
        let function_rva = u32_at(bytes, functions_at + ordinal * 4) as usize;
        return Some(mapped + function_rva);
    }
    None
}

// Extracts `name` from the payload and runs it from memory.
pub fn run(name: &str, arguments: &[String]) -> Result<(), String> {
    // A GUI-subsystem process has no stderr to read a failure from, so the
    // stages also go to a file, for when something refuses silently.
    fn trace(message: &str) {
        use std::io::Write;
        let Some(folder) = std::env::var_os("LOCALAPPDATA") else { return };
        let path = std::path::Path::new(&folder).join("PrismShade").join("ramhost.log");
        if let Some(parent) = path.parent() {
            let _ = std::fs::create_dir_all(parent);
        }
        if let Ok(mut file) = std::fs::OpenOptions::new().create(true).append(true).open(path) {
            let _ = writeln!(file, "{message}");
        }
    }
    trace(&format!("run {name}: reading the payload"));
    let bytes =
        payload_file(name).ok_or_else(|| format!("{name} is not in this build's payload"))?;
    trace(&format!("run {name}: {} bytes, mapping", bytes.len()));
    let result = unsafe { map_and_run(bytes, name, arguments) };
    trace(&format!("run {name}: finished {result:?}"));
    result
}
