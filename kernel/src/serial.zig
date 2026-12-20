const serial_port: u16 = 0x3F8;

fn outb(port: u16, value: u8) void {
    asm volatile ("outb %[value], %[port]"
        :
        : [value] "{al}" (value),
          [port] "{dx}" (port),
    );
}

pub fn tryByte(b: u8) bool {
    const status = asm volatile ("inb %[port], %[value]"
        : [value] "={al}" (-> u8),
        : [port] "{dx}" (@as(u16, serial_port + 5)),
    );
    if (status == 0xff) return true;
    if (status & 0x20 == 0) return false;
    outb(serial_port, b);
    return true;
}

fn writeByte(b: u8) void {
    // 起動診断とpanicはスケジューラの再試行に頼れない。UART故障時も停止へ進める。
    for (0..65536) |_| {
        if (tryByte(b)) return;
        asm volatile ("pause");
    }
}

pub fn write(text: []const u8) void {
    for (text) |ch| {
        if (ch == '\n') writeByte('\r');
        writeByte(ch);
    }
}

pub fn init() void {
    outb(serial_port + 1, 0x00);
    outb(serial_port + 3, 0x80);
    outb(serial_port + 0, 0x03);
    outb(serial_port + 1, 0x00);
    outb(serial_port + 3, 0x03);
    outb(serial_port + 2, 0xC7);
    outb(serial_port + 4, 0x0B);
}

pub fn writeHexRaw(value: u64) void {
    const hex = "0123456789abcdef";
    write("0x");
    var shift: u6 = 60;
    while (true) {
        const nibble: u4 = @intCast((value >> shift) & 0xF);
        writeByte(hex[nibble]);
        if (shift == 0) break;
        shift -= 4;
    }
}
