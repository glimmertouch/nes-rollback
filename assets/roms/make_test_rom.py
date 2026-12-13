#!/usr/bin/env python3
"""
生成一个极简但 100% 合法的红白机测试卡带 (test.nes, iNES NROM-128 格式, 24KB):
- 每帧 VBlank (NMI) 时，6502 CPU 会真实读取手柄 1 ($4016) 和手柄 2 ($4017) 的 8 个按键，
  存入零页内存 $00 / $01，递增帧计数器 $02，并把按键与帧号异或后写入 PPU 背景调色板，
  既能在画面上看到颜色变化，又能验证按键确实改变了 6502 状态与快照内容。
"""
import pathlib

def build_nes_rom(out_path: pathlib.Path) -> None:
    # 16-byte iNES header: 1x 16KB PRG-ROM, 1x 8KB CHR-ROM, Mapper 0 (NROM)
    header = bytearray(b"NES\x1a\x01\x01\x00\x00" + b"\x00" * 8)

    prg = bytearray(16384)
    # 6502 code at $C000 (offset 0 in 16KB PRG mirrored at $8000 and $C000)
    code = bytearray()

    def emit(*bs: int) -> None:
        code.extend(bs)

    # Reset ($C000):
    emit(0x78)              # SEI
    emit(0xD8)              # CLD
    emit(0xA2, 0xFF)        # LDX #$FF
    emit(0x9A)              # TXS
    # Wait 2 VBlanks for PPU warmup
    for _ in range(2):
        loop = len(code)
        emit(0x2C, 0x02, 0x20)  # BIT $2002 (PPUSTATUS)
        rel = (loop - (len(code) + 2)) & 0xFF
        emit(0x10, rel)         # BPL loop

    # Clear zero-page $00..$03
    emit(0xA9, 0x00)        # LDA #$00
    emit(0x85, 0x00)        # STA $00 (p1_keys)
    emit(0x85, 0x01)        # STA $01 (p2_keys)
    emit(0x85, 0x02)        # STA $02 (frame_cnt)

    # Enable NMI on VBlank ($2000 = $80) and background rendering ($2001 = $08)
    emit(0xA9, 0x80)        # LDA #$80
    emit(0x8D, 0x00, 0x20)  # STA $2000 (PPUCTRL)
    emit(0xA9, 0x08)        # LDA #$08
    emit(0x8D, 0x01, 0x20)  # STA $2001 (PPUMASK)

    # Main idle loop: wait for NMI each frame
    idle = len(code)
    emit(0x4C, idle & 0xFF, 0xC0 + (idle >> 8))  # JMP idle

    # NMI handler: runs once per video frame (60Hz)
    nmi_addr = 0xC000 + len(code)
    emit(0x48)              # PHA
    emit(0x8A)              # TXA
    emit(0x48)              # PHA

    # Latch joypads: write 1 then 0 to $4016
    emit(0xA9, 0x01)        # LDA #$01
    emit(0x8D, 0x16, 0x40)  # STA $4016
    emit(0xA9, 0x00)        # LDA #$00
    emit(0x8D, 0x16, 0x40)  # STA $4016

    # Read 8 buttons from P1 ($4016) into $00 and P2 ($4017) into $01
    emit(0xA2, 0x08)        # LDX #$08
    read_loop = len(code)
    emit(0xAD, 0x16, 0x40)  # LDA $4016
    emit(0x4A)              # LSR A (bit 0 -> Carry)
    emit(0x26, 0x00)        # ROL $00
    emit(0xAD, 0x17, 0x40)  # LDA $4017
    emit(0x4A)              # LSR A
    emit(0x26, 0x01)        # ROL $01
    emit(0xCA)              # DEX
    rel = (read_loop - (len(code) + 2)) & 0xFF
    emit(0xD0, rel)         # BNE read_loop

    # Increment frame counter $02 and accumulate P1/P2 history into $03
    emit(0xE6, 0x02)        # INC $02
    emit(0xA5, 0x03)        # LDA $03 (carry previous accumulated state!)
    emit(0x18)              # CLC
    emit(0x65, 0x00)        # ADC $00 (add P1 buttons)
    emit(0x45, 0x01)        # EOR $01 (mix P2 buttons)
    emit(0x65, 0x02)        # ADC $02 (add frame counter)
    emit(0x85, 0x03)        # STA $03

    # Update universal background color at PPU $3F00 so rendered pixels visibly change
    emit(0x2C, 0x02, 0x20)  # BIT $2002 (reset PPU address latch)
    emit(0xA9, 0x3F)        # LDA #$3F
    emit(0x8D, 0x06, 0x20)  # STA $2006
    emit(0xA9, 0x00)        # LDA #$00
    emit(0x8D, 0x06, 0x20)  # STA $2006
    emit(0xA5, 0x03)        # LDA $03
    emit(0x29, 0x3F)        # AND #$3F (valid NES palette index 0..63)
    emit(0x8D, 0x07, 0x20)  # STA $2007 (PPUDATA)

    # Reset scroll ($2005 = 0, 0)
    emit(0xA9, 0x00)
    emit(0x8D, 0x05, 0x20)
    emit(0x8D, 0x05, 0x20)

    emit(0x68)              # PLA
    emit(0xAA)              # TAX
    emit(0x68)              # PLA
    emit(0x40)              # RTI

    # IRQ handler: just RTI
    irq_addr = 0xC000 + len(code)
    emit(0x40)              # RTI

    prg[0:len(code)] = code
    # 6502 interrupt vectors at $FFFA-$FFFF (offsets 0x3FFA-0x3FFF in 16KB PRG)
    prg[0x3FFA:0x3FFC] = nmi_addr.to_bytes(2, "little")
    prg[0x3FFC:0x3FFE] = (0xC000).to_bytes(2, "little")
    prg[0x3FFE:0x4000] = irq_addr.to_bytes(2, "little")

    chr_rom = bytearray(8192)  # blank 8KB CHR tiles
    out_path.write_bytes(header + prg + chr_rom)
    print(f"Generated {out_path} ({len(header) + len(prg) + len(chr_rom)} bytes)")

if __name__ == "__main__":
    build_nes_rom(pathlib.Path(__file__).resolve().parent / "test.nes")
