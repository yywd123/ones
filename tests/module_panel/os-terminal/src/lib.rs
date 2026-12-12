//! os-terminal 的 C ABI 外壳。
//!
//! 上游 crate 只提供 Rust API，而且要求宿主的 allocator 和 panic 出口。这里把两件事
//! 都转交给调用方：`terminal_new` 收一对 malloc/free，panic 消息交给 `ones_panic_sink`。
//! 结构体布局与 `tests/module_panel/src/stub.c` 里的 `terminal_display_t` 一致。
#![no_std]

extern crate alloc;

use core::alloc::{GlobalAlloc, Layout};
use core::fmt::{self, Write};
use core::panic::PanicInfo;
use core::sync::atomic::{AtomicUsize, Ordering};

use os_terminal::font::AbGlyphFont;
use os_terminal::{DrawTarget, Rgb, Terminal};

static ALLOCATE: AtomicUsize = AtomicUsize::new(0);
static RELEASE: AtomicUsize = AtomicUsize::new(0);

struct CallerAllocator;

unsafe impl GlobalAlloc for CallerAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        let allocate: extern "C" fn(u64) -> *mut u8 =
            core::mem::transmute(ALLOCATE.load(Ordering::Relaxed));
        // 上游的分配器只传 size，丢弃了 Layout.align——调用方保证 16 对齐即可。
        allocate(layout.size() as u64)
    }

    unsafe fn dealloc(&self, pointer: *mut u8, _layout: Layout) {
        let release: extern "C" fn(*mut u8) =
            core::mem::transmute(RELEASE.load(Ordering::Relaxed));
        release(pointer)
    }
}

#[global_allocator]
static GLOBAL: CallerAllocator = CallerAllocator;

extern "C" {
    fn ones_panic_sink(bytes: *const u8, length: u64) -> !;
}

/// panic 只留前 128 字节：guest 里没有格式化输出，够认出是哪句就停。
struct Sink {
    buffer: [u8; 128],
    length: usize,
}

impl Write for Sink {
    fn write_str(&mut self, text: &str) -> fmt::Result {
        for byte in text.as_bytes() {
            if self.length >= self.buffer.len() {
                break;
            }
            self.buffer[self.length] = *byte;
            self.length += 1;
        }
        Ok(())
    }
}

#[panic_handler]
fn panic(info: &PanicInfo) -> ! {
    let mut sink = Sink { buffer: [0; 128], length: 0 };
    let _ = write!(sink, "{}", info.message());
    unsafe { ones_panic_sink(sink.buffer.as_ptr(), sink.length as u64) }
}

#[repr(C)]
pub struct Display {
    width: u64,
    height: u64,
    buffer: *mut u32,
    pitch: u64,
    red_mask_size: u8,
    red_mask_shift: u8,
    green_mask_size: u8,
    green_mask_shift: u8,
    blue_mask_size: u8,
    blue_mask_shift: u8,
}

struct Surface {
    buffer: *mut u32,
    width: usize,
    height: usize,
    pitch: u64,
    span: usize,   /* 声明几何的字节数：贴图目标自己守边界，越界的像素直接丢 */
}

impl DrawTarget for Surface {
    fn size(&self) -> (usize, usize) {
        (self.width, self.height)
    }

    fn draw_pixel(&mut self, x: usize, y: usize, rgb: Rgb) {
        if self.buffer.is_null() {
            // 画布指针是 0：先把这件事单独报出去，别混在别的 #PF 里。
            unsafe { ones_panic_sink(b"surface-null".as_ptr(), 12) }
        }
        if x >= self.width || y >= self.height {
            return;
        }
        let offset = y * self.pitch as usize + x * 4;
        if offset + 4 > self.span {
            return;
        }
        let pixel = ((rgb.0 as u32) << 16) | ((rgb.1 as u32) << 8) | rgb.2 as u32;
        unsafe {
            /* 字节算术：*mut u32 的 add() 会再乘 4，pitch 本来就是字节，混用会写偏。 */
            let bytes = self.buffer as *mut u8;
            (bytes.add(offset) as *mut u32).write_volatile(pixel);
        }
    }
}

#[no_mangle]
pub extern "C" fn terminal_new(
    display: *const Display,
    font_buffer: *const u8,
    font_buffer_size: u64,
    font_size_bits: u32,
    allocate: extern "C" fn(u64) -> *mut u8,
    release: extern "C" fn(*mut u8),
) -> *mut Terminal<Surface> {
    if display.is_null() || font_buffer.is_null() || font_buffer_size == 0 {
        return core::ptr::null_mut();
    }
    ALLOCATE.store(allocate as usize, Ordering::Relaxed);
    RELEASE.store(release as usize, Ordering::Relaxed);

    let display = unsafe { &*display };
    if display.buffer.is_null() {
        return core::ptr::null_mut();
    }
    /* 几何必须是 C 侧声明的那一份；读错字段会变成"在画布外面画"，比崩溃更难查。 */
    if display.width == 0 || display.width > 8192 || display.height == 0
        || display.height > 8192 || display.pitch < display.width * 4
    {
        return core::ptr::null_mut();
    }
    let font: &'static [u8] =
        unsafe { core::slice::from_raw_parts(font_buffer, font_buffer_size as usize) };
    let font_manager = AbGlyphFont::new(f32::from_bits(font_size_bits), font);
    let surface = Surface {
        buffer: display.buffer,
        width: display.width as usize,
        height: display.height as usize,
        pitch: display.pitch,
        span: display.width as usize * display.height as usize * 4,
    };
    let terminal = Terminal::new(surface, alloc::boxed::Box::new(font_manager));
    alloc::boxed::Box::into_raw(alloc::boxed::Box::new(terminal))
}

#[no_mangle]
pub unsafe extern "C" fn terminal_process(
    terminal: *mut Terminal<Surface>,
    bytes: *const u8,
    length: u64,
) {
    if terminal.is_null() || bytes.is_null() {
        return;
    }
    (*terminal).process(core::slice::from_raw_parts(bytes, length as usize))
}

#[no_mangle]
pub unsafe extern "C" fn terminal_flush(terminal: *mut Terminal<Surface>) {
    if !terminal.is_null() {
        (*terminal).flush()
    }
}

#[no_mangle]
pub unsafe extern "C" fn terminal_rows(terminal: *mut Terminal<Surface>) -> u64 {
    if terminal.is_null() {
        return 0;
    }
    (*terminal).rows() as u64
}
