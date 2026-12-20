use oozextract::Extractor;
use std::cell::RefCell;
thread_local! { static DEC:RefCell<Extractor>=RefCell::new(Extractor::new()); }
#[no_mangle]
pub unsafe extern "C" fn unpack_bytes(src:*const u8, len:usize, dst:*mut u8, cap:usize) -> isize {
    if src.is_null() || dst.is_null() || len==0 || cap==0 || len>268435456 || cap>268435456 {return -1;}
    let data=std::slice::from_raw_parts(src,len);
    let out=std::slice::from_raw_parts_mut(dst,cap);
    std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
        DEC.with(|d| match d.borrow_mut().read_from_slice(data,out) {Ok(n)=>n as isize, Err(_)=>-1})
    })).unwrap_or(-2)
}
