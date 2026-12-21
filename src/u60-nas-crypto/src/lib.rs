use aes::cipher::{BlockCipherEncrypt, KeyInit};
use aes::{Aes128, Block};
use oxirush_security::identity::Algorithm;
use oxirush_security::milenage::{K, Milenage, Op, Opc};
use oxirush_security::nas_5gs::KNasEnc;
use oxirush_security::{Bearer, CipheringContext, Direction, Zuc};
use std::slice;

fn fixed<const N: usize>(ptr: *const u8) -> Option<[u8; N]> {
    if ptr.is_null() { return None; }
    let mut value = [0u8; N];
    unsafe { value.copy_from_slice(slice::from_raw_parts(ptr, N)); }
    Some(value)
}

#[unsafe(no_mangle)]
pub extern "C" fn u60_aes128_ecb(key: *const u8, block: *mut u8) -> i32 {
    let Some(key) = fixed::<16>(key) else { return -1; };
    if block.is_null() { return -1; }
    let cipher = Aes128::new_from_slice(&key).expect("AES-128 key length");
    let data = unsafe { slice::from_raw_parts_mut(block, 16) };
    let mut encrypted = Block::default();
    encrypted.copy_from_slice(data);
    cipher.encrypt_block(&mut encrypted);
    data.copy_from_slice(&encrypted);
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn u60_nas_cipher(
    key: *const u8, algorithm: u8, count: u32, bearer: u8, direction: u8,
    data: *mut u8, length: usize,
) -> i32 {
    let Some(key) = fixed::<16>(key) else { return -1; };
    if data.is_null() && length != 0 { return -1; }
    if length == 0 { return 0; }
    let Ok(algorithm) = Algorithm::try_from(algorithm) else { return -2; };
    let Ok(bearer) = Bearer::try_from(bearer) else { return -3; };
    let direction = match direction { 0 => Direction::Uplink, 1 => Direction::Downlink, _ => return -4 };
    let key = KNasEnc::new(&key);
    let context = CipheringContext::new(&key, algorithm);
    let data = unsafe { slice::from_raw_parts_mut(data, length) };
    context.cipher(count, bearer, direction, data);
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn u60_zuc_keystream(key: *const u8, iv: *const u8, words: *mut u32, count: usize) -> i32 {
    let Some(key) = fixed::<16>(key) else { return -1; };
    let Some(iv) = fixed::<16>(iv) else { return -1; };
    if words.is_null() && count != 0 { return -1; }
    if count == 0 { return 0; }
    let words = unsafe { slice::from_raw_parts_mut(words, count) };
    Zuc::new(&key, &iv).fill(words);
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn u60_milenage_opc(key: *const u8, op: *const u8, out: *mut u8) -> i32 {
    let Some(key) = fixed::<16>(key) else { return -1; };
    let Some(op) = fixed::<16>(op) else { return -1; };
    if out.is_null() { return -1; }
    let k = K::new(&key);
    let op = Op::new(&op);
    let opc = Opc::from_op(&k, &op);
    unsafe { slice::from_raw_parts_mut(out, 16).copy_from_slice(opc.as_octets()); }
    0
}

#[unsafe(no_mangle)]
pub extern "C" fn u60_milenage_f2345(
    key: *const u8, opc: *const u8, rand: *const u8,
    res: *mut u8, ck: *mut u8, ik: *mut u8, ak: *mut u8,
) -> i32 {
    let Some(key) = fixed::<16>(key) else { return -1; };
    let Some(opc) = fixed::<16>(opc) else { return -1; };
    let Some(rand) = fixed::<16>(rand) else { return -1; };
    if res.is_null() || ck.is_null() || ik.is_null() || ak.is_null() { return -1; }
    let k = K::new(&key);
    let opc = Opc::new(&opc);
    let subscriber = Milenage::new(&k, &opc);
    let rand = oxirush_security::Rand::new(&rand);
    let (res_v, ck_v, ik_v, ak_v) = subscriber.f2345(&rand);
    unsafe {
        slice::from_raw_parts_mut(res, 8).copy_from_slice(res_v.as_octets());
        slice::from_raw_parts_mut(ck, 16).copy_from_slice(ck_v.as_octets());
        slice::from_raw_parts_mut(ik, 16).copy_from_slice(ik_v.as_octets());
        slice::from_raw_parts_mut(ak, 6).copy_from_slice(ak_v.as_octets());
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn published_milenage_opc_and_outputs() {
        let key = [0x46,0x5b,0x5c,0xe8,0xb1,0x99,0xb4,0x9f,0xaa,0x5f,0x0a,0x2e,0xe2,0x38,0xa6,0xbc];
        let op = [0xcd,0xc2,0x02,0xd5,0x12,0x3e,0x20,0xf6,0x2b,0x6d,0x67,0x6a,0xc7,0x2c,0xb3,0x18];
        let mut opc = [0; 16];
        assert_eq!(u60_milenage_opc(key.as_ptr(), op.as_ptr(), opc.as_mut_ptr()), 0);
        assert_eq!(opc, [0xcd,0x63,0xcb,0x71,0x95,0x4a,0x9f,0x4e,0x48,0xa5,0x99,0x4e,0x37,0xa0,0x2b,0xaf]);
    }
}
