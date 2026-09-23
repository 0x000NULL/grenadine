// Hand-assembled R5900 decode vectors. Included by tests/unit/decode_test.cpp with
//   V(word, Op::NAME, rs, rt, rd, sa, imm, target)
// rs/rt/rd/sa are the RAW bit fields (25..21, 20..16, 15..11, 10..6) of the word, whatever
// the operand form calls them (COP1 ft/fs/fd, VU dest/it/is/id all round-trip through them).
// imm/target are the values Decoded must carry: sext(imm16) for signed forms, zext for
// ANDI/ORI/XORI, sext(imm5) for VIADDI, zext(imm15) for VCALLMS, 0 when the form has none.
//
// Every word was packed from hand-chosen field values with the standard MIPS layout
//   31..26 op | 25..21 rs | 20..16 rt | 15..11 rd | 10..6 sa | 5..0 funct | 15..0 imm | 25..0 target
// and opcode/function numbers from ps2tek "EE Instruction Decoding" (via ee_decode.h). Words
// in parentheses in a comment are encodings known independently (common toolchain output) and
// double as sanity anchors for the packing. COP2 macro layout: bit 25 set, dest 24..21, ft 20..16,
// fs 15..11, fd 10..6, funct 5..0; special2 index = (fd << 2) | (funct & 3). VDIV-family selectors
// fsf = bits 22..21, ftf = bits 24..23 follow the VU lower-instruction layout (ps2tek VU0 macro
// table). VCALLMS imm15 = bits 20..6.
// clang-format off

// ---- primary opcode table (ps2tek: EE Instruction Decoding, main table)
V(0x08040000u, Op::J        ,  0,  4,  0,  0,       0, 0x0040000u)  // j 0x100000 (target field 0x40000)
V(0x0C040000u, Op::JAL      ,  0,  4,  0,  0,       0, 0x0040000u)  // jal 0x100000
V(0x0BFFFFFFu, Op::J        , 31, 31, 31, 31,       0, 0x3FFFFFFu)  // j with all 26 target bits set
V(0x1000FFFFu, Op::BEQ      ,  0,  0, 31, 31,      -1, 0x0000000u)  // beq $0,$0,-1 (self-loop idiom)
V(0x10430010u, Op::BEQ      ,  2,  3,  0,  0,      16, 0x0000000u)  // beq $v0,$v1,+16
V(0x1485FFFDu, Op::BNE      ,  4,  5, 31, 31,      -3, 0x0000000u)  // bne $a0,$a1,-3
V(0x18C07FFFu, Op::BLEZ     ,  6,  0, 15, 31,   32767, 0x0000000u)  // blez $a2,+0x7fff (max positive offset)
V(0x1CE08000u, Op::BGTZ     ,  7,  0, 16,  0,  -32768, 0x0000000u)  // bgtz $a3,-0x8000 (min negative offset)
V(0x2109FFFFu, Op::ADDI     ,  8,  9, 31, 31,      -1, 0x0000000u)  // addi $t1,$t0,-1
V(0x27BDFFF0u, Op::ADDIU    , 29, 29, 31, 31,     -16, 0x0000000u)  // addiu $sp,$sp,-16 (0x27BDFFF0)
V(0x24030040u, Op::ADDIU    ,  0,  3,  0,  1,      64, 0x0000000u)  // addiu $v1,$zero,0x40
V(0x2843FFFEu, Op::SLTI     ,  2,  3, 31, 31,      -2, 0x0000000u)  // slti $v1,$v0,-2
V(0x2C438000u, Op::SLTIU    ,  2,  3, 16,  0,  -32768, 0x0000000u)  // sltiu $v1,$v0,0x8000 (imm still sign-extended)
V(0x3084FFFFu, Op::ANDI     ,  4,  4, 31, 31,   65535, 0x0000000u)  // andi $a0,$a0,0xffff (zero-extended imm)
V(0x34848001u, Op::ORI      ,  4,  4, 16,  0,   32769, 0x0000000u)  // ori $a0,$a0,0x8001 (zero-extended)
V(0x38A600FFu, Op::XORI     ,  5,  6,  0,  3,     255, 0x0000000u)  // xori $a2,$a1,0xff
V(0x3C021234u, Op::LUI      ,  0,  2,  2,  8,    4660, 0x0000000u)  // lui $v0,0x1234 (0x3C021234)
V(0x3C028000u, Op::LUI      ,  0,  2, 16,  0,  -32768, 0x0000000u)  // lui $v0,0x8000 (imm sign-extended)
V(0x50430004u, Op::BEQL     ,  2,  3,  0,  0,       4, 0x0000000u)  // beql $v0,$v1,+4
V(0x5440FFF8u, Op::BNEL     ,  2,  0, 31, 31,      -8, 0x0000000u)  // bnel $v0,$zero,-8
V(0x59200002u, Op::BLEZL    ,  9,  0,  0,  0,       2, 0x0000000u)  // blezl $t1,+2
V(0x5D20FFFFu, Op::BGTZL    ,  9,  0, 31, 31,      -1, 0x0000000u)  // bgtzl $t1,-1
V(0x614B0100u, Op::DADDI    , 10, 11,  0,  4,     256, 0x0000000u)  // daddi $t3,$t2,0x100
V(0x654BFF00u, Op::DADDIU   , 10, 11, 31, 28,    -256, 0x0000000u)  // daddiu $t3,$t2,-0x100
V(0x68880007u, Op::LDL      ,  4,  8,  0,  0,       7, 0x0000000u)  // ldl $t0,7($a0)
V(0x6C880000u, Op::LDR      ,  4,  8,  0,  0,       0, 0x0000000u)  // ldr $t0,0($a0)
V(0x7BA80000u, Op::LQ       , 29,  8,  0,  0,       0, 0x0000000u)  // lq $t0,0($sp) (0x7BA80000)
V(0x7BA8FFF0u, Op::LQ       , 29,  8, 31, 31,     -16, 0x0000000u)  // lq $t0,-16($sp)
V(0x7FA80010u, Op::SQ       , 29,  8,  0,  0,      16, 0x0000000u)  // sq $t0,16($sp)
V(0x80820000u, Op::LB       ,  4,  2,  0,  0,       0, 0x0000000u)  // lb $v0,0($a0)
V(0x84820002u, Op::LH       ,  4,  2,  0,  0,       2, 0x0000000u)  // lh $v0,2($a0)
V(0x88820003u, Op::LWL      ,  4,  2,  0,  0,       3, 0x0000000u)  // lwl $v0,3($a0)
V(0x8FBF001Cu, Op::LW       , 29, 31,  0,  0,      28, 0x0000000u)  // lw $ra,0x1c($sp) (0x8FBF001C)
V(0x8F998020u, Op::LW       , 28, 25, 16,  0,  -32736, 0x0000000u)  // lw $t9,-0x7fe0($gp) (negative got offset)
V(0x90820001u, Op::LBU      ,  4,  2,  0,  0,       1, 0x0000000u)  // lbu $v0,1($a0)
V(0x94820004u, Op::LHU      ,  4,  2,  0,  0,       4, 0x0000000u)  // lhu $v0,4($a0)
V(0x98820000u, Op::LWR      ,  4,  2,  0,  0,       0, 0x0000000u)  // lwr $v0,0($a0)
V(0x9C820008u, Op::LWU      ,  4,  2,  0,  0,       8, 0x0000000u)  // lwu $v0,8($a0)
V(0xA0850000u, Op::SB       ,  4,  5,  0,  0,       0, 0x0000000u)  // sb $a1,0($a0)
V(0xA4850002u, Op::SH       ,  4,  5,  0,  0,       2, 0x0000000u)  // sh $a1,2($a0)
V(0xA8850003u, Op::SWL      ,  4,  5,  0,  0,       3, 0x0000000u)  // swl $a1,3($a0)
V(0xAFBF0000u, Op::SW       , 29, 31,  0,  0,       0, 0x0000000u)  // sw $ra,0($sp) (0xAFBF0000)
V(0xB0850007u, Op::SDL      ,  4,  5,  0,  0,       7, 0x0000000u)  // sdl $a1,7($a0)
V(0xB4850000u, Op::SDR      ,  4,  5,  0,  0,       0, 0x0000000u)  // sdr $a1,0($a0)
V(0xB8850000u, Op::SWR      ,  4,  5,  0,  0,       0, 0x0000000u)  // swr $a1,0($a0)
V(0xBC940000u, Op::CACHE    ,  4, 20,  0,  0,       0, 0x0000000u)  // cache 0x14,0($a0) (op in rt)
V(0xC48C0020u, Op::LWC1     ,  4, 12,  0,  0,      32, 0x0000000u)  // lwc1 $f12,0x20($a0)
V(0xCC800040u, Op::PREF     ,  4,  0,  0,  1,      64, 0x0000000u)  // pref 0,0x40($a0)
V(0xD8810010u, Op::LQC2     ,  4,  1,  0,  0,      16, 0x0000000u)  // lqc2 vf1,0x10($a0)
V(0xDFA80008u, Op::LD       , 29,  8,  0,  0,       8, 0x0000000u)  // ld $t0,8($sp) (0xDFA80008)
V(0xE48C0020u, Op::SWC1     ,  4, 12,  0,  0,      32, 0x0000000u)  // swc1 $f12,0x20($a0)
V(0xF881FFF0u, Op::SQC2     ,  4,  1, 31, 31,     -16, 0x0000000u)  // sqc2 vf1,-0x10($a0)
V(0xFFBF0008u, Op::SD       , 29, 31,  0,  0,       8, 0x0000000u)  // sd $ra,8($sp) (0xFFBF0008)

// ---- SPECIAL, funct bits 5..0 (ps2tek: SPECIAL table)
V(0x00000000u, Op::SLL      ,  0,  0,  0,  0,       0, 0x0000000u)  // sll $0,$0,0 = nop (word 0)
V(0x00021080u, Op::SLL      ,  0,  2,  2,  2,       0, 0x0000000u)  // sll $v0,$v0,2 (0x00021080)
V(0x00021FC2u, Op::SRL      ,  0,  2,  3, 31,       0, 0x0000000u)  // srl $v1,$v0,31
V(0x00021C03u, Op::SRA      ,  0,  2,  3, 16,       0, 0x0000000u)  // sra $v1,$v0,16
V(0x00821804u, Op::SLLV     ,  4,  2,  3,  0,       0, 0x0000000u)  // sllv $v1,$v0,$a0
V(0x00821806u, Op::SRLV     ,  4,  2,  3,  0,       0, 0x0000000u)  // srlv $v1,$v0,$a0
V(0x00821807u, Op::SRAV     ,  4,  2,  3,  0,       0, 0x0000000u)  // srav $v1,$v0,$a0
V(0x03E00008u, Op::JR       , 31,  0,  0,  0,       0, 0x0000000u)  // jr $ra (0x03E00008)
V(0x03200008u, Op::JR       , 25,  0,  0,  0,       0, 0x0000000u)  // jr $t9
V(0x0320F809u, Op::JALR     , 25,  0, 31,  0,       0, 0x0000000u)  // jalr $t9 (0x0320F809, rd=$ra)
V(0x03204009u, Op::JALR     , 25,  0,  8,  0,       0, 0x0000000u)  // jalr $t0,$t9 (explicit rd)
V(0x0085100Au, Op::MOVZ     ,  4,  5,  2,  0,       0, 0x0000000u)  // movz $v0,$a0,$a1
V(0x0085100Bu, Op::MOVN     ,  4,  5,  2,  0,       0, 0x0000000u)  // movn $v0,$a0,$a1
V(0x0000000Cu, Op::SYSCALL  ,  0,  0,  0,  0,       0, 0x0000000u)  // syscall (code 0)
V(0x02AF378Cu, Op::SYSCALL  , 21, 15,  6, 30,       0, 0x0000000u)  // syscall with code 0xABCDE in bits 25..6
V(0x0000000Du, Op::BREAK    ,  0,  0,  0,  0,       0, 0x0000000u)  // break 0
V(0x000001CDu, Op::BREAK    ,  0,  0,  0,  7,       0, 0x0000000u)  // break 7
V(0x0000000Fu, Op::SYNC     ,  0,  0,  0,  0,       0, 0x0000000u)  // sync (0x0000000F)
V(0x0000040Fu, Op::SYNC     ,  0,  0,  0, 16,       0, 0x0000000u)  // sync.p (stype 0x10 in sa)
V(0x00001010u, Op::MFHI     ,  0,  0,  2,  0,       0, 0x0000000u)  // mfhi $v0
V(0x00800011u, Op::MTHI     ,  4,  0,  0,  0,       0, 0x0000000u)  // mthi $a0
V(0x00001012u, Op::MFLO     ,  0,  0,  2,  0,       0, 0x0000000u)  // mflo $v0 (0x00001012)
V(0x00800013u, Op::MTLO     ,  4,  0,  0,  0,       0, 0x0000000u)  // mtlo $a0
V(0x00821814u, Op::DSLLV    ,  4,  2,  3,  0,       0, 0x0000000u)  // dsllv $v1,$v0,$a0
V(0x00821816u, Op::DSRLV    ,  4,  2,  3,  0,       0, 0x0000000u)  // dsrlv $v1,$v0,$a0
V(0x00821817u, Op::DSRAV    ,  4,  2,  3,  0,       0, 0x0000000u)  // dsrav $v1,$v0,$a0
V(0x00430018u, Op::MULT     ,  2,  3,  0,  0,       0, 0x0000000u)  // mult $v0,$v1 (0x00430018)
V(0x00432018u, Op::MULT     ,  2,  3,  4,  0,       0, 0x0000000u)  // mult $a0,$v0,$v1 (R5900 rd form)
V(0x00430019u, Op::MULTU    ,  2,  3,  0,  0,       0, 0x0000000u)  // multu $v0,$v1
V(0x0043001Au, Op::DIV      ,  2,  3,  0,  0,       0, 0x0000000u)  // div $zero,$v0,$v1 (0x0043001A)
V(0x0043001Bu, Op::DIVU     ,  2,  3,  0,  0,       0, 0x0000000u)  // divu $zero,$v0,$v1
V(0x00851020u, Op::ADD      ,  4,  5,  2,  0,       0, 0x0000000u)  // add $v0,$a0,$a1
V(0x00851021u, Op::ADDU     ,  4,  5,  2,  0,       0, 0x0000000u)  // addu $v0,$a0,$a1
V(0x00851022u, Op::SUB      ,  4,  5,  2,  0,       0, 0x0000000u)  // sub $v0,$a0,$a1
V(0x00851023u, Op::SUBU     ,  4,  5,  2,  0,       0, 0x0000000u)  // subu $v0,$a0,$a1
V(0x00851024u, Op::AND      ,  4,  5,  2,  0,       0, 0x0000000u)  // and $v0,$a0,$a1
V(0x00851025u, Op::OR       ,  4,  5,  2,  0,       0, 0x0000000u)  // or $v0,$a0,$a1
V(0x00802025u, Op::OR       ,  4,  0,  4,  0,       0, 0x0000000u)  // or $a0,$a0,$zero (move idiom, rd == rs)
V(0x00851026u, Op::XOR      ,  4,  5,  2,  0,       0, 0x0000000u)  // xor $v0,$a0,$a1
V(0x00851027u, Op::NOR      ,  4,  5,  2,  0,       0, 0x0000000u)  // nor $v0,$a0,$a1
V(0x00001028u, Op::MFSA     ,  0,  0,  2,  0,       0, 0x0000000u)  // mfsa $v0
V(0x00800029u, Op::MTSA     ,  4,  0,  0,  0,       0, 0x0000000u)  // mtsa $a0
V(0x0085102Au, Op::SLT      ,  4,  5,  2,  0,       0, 0x0000000u)  // slt $v0,$a0,$a1
V(0x0085102Bu, Op::SLTU     ,  4,  5,  2,  0,       0, 0x0000000u)  // sltu $v0,$a0,$a1
V(0x0085102Cu, Op::DADD     ,  4,  5,  2,  0,       0, 0x0000000u)  // dadd $v0,$a0,$a1
V(0x0043102Du, Op::DADDU    ,  2,  3,  2,  0,       0, 0x0000000u)  // daddu $v0,$v0,$v1 (0x0043102D)
V(0x0085102Eu, Op::DSUB     ,  4,  5,  2,  0,       0, 0x0000000u)  // dsub $v0,$a0,$a1
V(0x0085102Fu, Op::DSUBU    ,  4,  5,  2,  0,       0, 0x0000000u)  // dsubu $v0,$a0,$a1
V(0x00850030u, Op::TGE      ,  4,  5,  0,  0,       0, 0x0000000u)  // tge $a0,$a1 (code 0)
V(0x00850031u, Op::TGEU     ,  4,  5,  0,  0,       0, 0x0000000u)  // tgeu $a0,$a1
V(0x00850032u, Op::TLT      ,  4,  5,  0,  0,       0, 0x0000000u)  // tlt $a0,$a1
V(0x00850033u, Op::TLTU     ,  4,  5,  0,  0,       0, 0x0000000u)  // tltu $a0,$a1
V(0x00850034u, Op::TEQ      ,  4,  5,  0,  0,       0, 0x0000000u)  // teq $a0,$a1
V(0x0085FFF4u, Op::TEQ      ,  4,  5, 31, 31,       0, 0x0000000u)  // teq $a0,$a1 with code 0x3ff (bits 15..6)
V(0x00850036u, Op::TNE      ,  4,  5,  0,  0,       0, 0x0000000u)  // tne $a0,$a1
V(0x00021938u, Op::DSLL     ,  0,  2,  3,  4,       0, 0x0000000u)  // dsll $v1,$v0,4
V(0x0002193Au, Op::DSRL     ,  0,  2,  3,  4,       0, 0x0000000u)  // dsrl $v1,$v0,4
V(0x0002193Bu, Op::DSRA     ,  0,  2,  3,  4,       0, 0x0000000u)  // dsra $v1,$v0,4
V(0x0002103Cu, Op::DSLL32   ,  0,  2,  2,  0,       0, 0x0000000u)  // dsll32 $v0,$v0,0 (0x0002103C): shift = 32 + sa
V(0x00021FFCu, Op::DSLL32   ,  0,  2,  3, 31,       0, 0x0000000u)  // dsll32 $v1,$v0,31 (shift 63)
V(0x0002183Eu, Op::DSRL32   ,  0,  2,  3,  0,       0, 0x0000000u)  // dsrl32 $v1,$v0,0
V(0x00021FFFu, Op::DSRA32   ,  0,  2,  3, 31,       0, 0x0000000u)  // dsra32 $v1,$v0,31

// ---- REGIMM, rt bits 20..16 (ps2tek: REGIMM table)
V(0x0480FFFFu, Op::BLTZ     ,  4,  0, 31, 31,      -1, 0x0000000u)  // bltz $a0,-1
V(0x04810003u, Op::BGEZ     ,  4,  1,  0,  0,       3, 0x0000000u)  // bgez $a0,+3
V(0x0482FFFEu, Op::BLTZL    ,  4,  2, 31, 31,      -2, 0x0000000u)  // bltzl $a0,-2
V(0x04830005u, Op::BGEZL    ,  4,  3,  0,  0,       5, 0x0000000u)  // bgezl $a0,+5
V(0x0488FFFFu, Op::TGEI     ,  4,  8, 31, 31,      -1, 0x0000000u)  // tgei $a0,-1
V(0x04897FFFu, Op::TGEIU    ,  4,  9, 15, 31,   32767, 0x0000000u)  // tgeiu $a0,0x7fff
V(0x048A0000u, Op::TLTI     ,  4, 10,  0,  0,       0, 0x0000000u)  // tlti $a0,0
V(0x048B0001u, Op::TLTIU    ,  4, 11,  0,  0,       1, 0x0000000u)  // tltiu $a0,1
V(0x048C8000u, Op::TEQI     ,  4, 12, 16,  0,  -32768, 0x0000000u)  // teqi $a0,-0x8000
V(0x048E0100u, Op::TNEI     ,  4, 14,  0,  4,     256, 0x0000000u)  // tnei $a0,0x100
V(0x04900002u, Op::BLTZAL   ,  4, 16,  0,  0,       2, 0x0000000u)  // bltzal $a0,+2 (links $ra)
V(0x04110002u, Op::BGEZAL   ,  0, 17,  0,  0,       2, 0x0000000u)  // bgezal $zero,+2 (bal idiom)
V(0x0492FFFCu, Op::BLTZALL  ,  4, 18, 31, 31,      -4, 0x0000000u)  // bltzall $a0,-4
V(0x0493FFFCu, Op::BGEZALL  ,  4, 19, 31, 31,      -4, 0x0000000u)  // bgezall $a0,-4
V(0x04980003u, Op::MTSAB    ,  4, 24,  0,  0,       3, 0x0000000u)  // mtsab $a0,3
V(0x04990001u, Op::MTSAH    ,  4, 25,  0,  0,       1, 0x0000000u)  // mtsah $a0,1

// ---- COP0 (op 0x10): rs selects MFC0/MTC0/BC0, bit 25 (CO) + funct selects TLB/ERET/EI/DI
V(0x40086000u, Op::MFC0     ,  0,  8, 12,  0,       0, 0x0000000u)  // mfc0 $t0,$12 Status (0x40086000)
V(0x40886000u, Op::MTC0     ,  4,  8, 12,  0,       0, 0x0000000u)  // mtc0 $t0,$12 (0x40886000)
V(0x40804800u, Op::MTC0     ,  4,  0,  9,  0,       0, 0x0000000u)  // mtc0 $zero,$9 Count
V(0x41000004u, Op::BC0F     ,  8,  0,  0,  0,       4, 0x0000000u)  // bc0f +4
V(0x4101FFFFu, Op::BC0T     ,  8,  1, 31, 31,      -1, 0x0000000u)  // bc0t -1
V(0x41020004u, Op::BC0FL    ,  8,  2,  0,  0,       4, 0x0000000u)  // bc0fl +4
V(0x4103FFFFu, Op::BC0TL    ,  8,  3, 31, 31,      -1, 0x0000000u)  // bc0tl -1
V(0x42000001u, Op::TLBR     , 16,  0,  0,  0,       0, 0x0000000u)  // tlbr (0x42000001)
V(0x42000002u, Op::TLBWI    , 16,  0,  0,  0,       0, 0x0000000u)  // tlbwi (0x42000002)
V(0x42000006u, Op::TLBWR    , 16,  0,  0,  0,       0, 0x0000000u)  // tlbwr
V(0x42000008u, Op::TLBP     , 16,  0,  0,  0,       0, 0x0000000u)  // tlbp
V(0x42000018u, Op::ERET     , 16,  0,  0,  0,       0, 0x0000000u)  // eret (0x42000018)
V(0x42000038u, Op::EI       , 16,  0,  0,  0,       0, 0x0000000u)  // ei (0x42000038)
V(0x42000039u, Op::DI       , 16,  0,  0,  0,       0, 0x0000000u)  // di (0x42000039)

// ---- COP1 (op 0x11): rs = MFC1 0/CFC1 2/MTC1 4/CTC1 6/BC1 8/S 0x10/W 0x14; ft=rt fs=rd fd=sa
V(0x44020000u, Op::MFC1     ,  0,  2,  0,  0,       0, 0x0000000u)  // mfc1 $v0,$f0 (0x44020000)
V(0x4442F800u, Op::CFC1     ,  2,  2, 31,  0,       0, 0x0000000u)  // cfc1 $v0,$31 (FCR31)
V(0x44846000u, Op::MTC1     ,  4,  4, 12,  0,       0, 0x0000000u)  // mtc1 $a0,$f12 (0x44846000)
V(0x44C4F800u, Op::CTC1     ,  6,  4, 31,  0,       0, 0x0000000u)  // ctc1 $a0,$31
V(0x45000003u, Op::BC1F     ,  8,  0,  0,  0,       3, 0x0000000u)  // bc1f +3
V(0x4501FFFEu, Op::BC1T     ,  8,  1, 31, 31,      -2, 0x0000000u)  // bc1t -2 (0x4501FFFE)
V(0x45020003u, Op::BC1FL    ,  8,  2,  0,  0,       3, 0x0000000u)  // bc1fl +3
V(0x4503FFFEu, Op::BC1TL    ,  8,  3, 31, 31,      -2, 0x0000000u)  // bc1tl -2
V(0x46041000u, Op::ADD_S    , 16,  4,  2,  0,       0, 0x0000000u)  // add.s $f0,$f2,$f4 (0x46041000)
V(0x46041001u, Op::SUB_S    , 16,  4,  2,  0,       0, 0x0000000u)  // sub.s $f0,$f2,$f4
V(0x46041182u, Op::MUL_S    , 16,  4,  2,  6,       0, 0x0000000u)  // mul.s $f6,$f2,$f4
V(0x46041183u, Op::DIV_S    , 16,  4,  2,  6,       0, 0x0000000u)  // div.s $f6,$f2,$f4
V(0x46040184u, Op::SQRT_S   , 16,  4,  0,  6,       0, 0x0000000u)  // sqrt.s $f6,$f4 (source in ft on the R5900)
V(0x46001185u, Op::ABS_S    , 16,  0,  2,  6,       0, 0x0000000u)  // abs.s $f6,$f2
V(0x46001186u, Op::MOV_S    , 16,  0,  2,  6,       0, 0x0000000u)  // mov.s $f6,$f2
V(0x46001187u, Op::NEG_S    , 16,  0,  2,  6,       0, 0x0000000u)  // neg.s $f6,$f2
V(0x46041196u, Op::RSQRT_S  , 16,  4,  2,  6,       0, 0x0000000u)  // rsqrt.s $f6,$f2,$f4
V(0x46041018u, Op::ADDA_S   , 16,  4,  2,  0,       0, 0x0000000u)  // adda.s $f2,$f4
V(0x46041019u, Op::SUBA_S   , 16,  4,  2,  0,       0, 0x0000000u)  // suba.s $f2,$f4
V(0x4604101Au, Op::MULA_S   , 16,  4,  2,  0,       0, 0x0000000u)  // mula.s $f2,$f4
V(0x4604119Cu, Op::MADD_S   , 16,  4,  2,  6,       0, 0x0000000u)  // madd.s $f6,$f2,$f4
V(0x4604119Du, Op::MSUB_S   , 16,  4,  2,  6,       0, 0x0000000u)  // msub.s $f6,$f2,$f4
V(0x4604101Eu, Op::MADDA_S  , 16,  4,  2,  0,       0, 0x0000000u)  // madda.s $f2,$f4
V(0x4604101Fu, Op::MSUBA_S  , 16,  4,  2,  0,       0, 0x0000000u)  // msuba.s $f2,$f4
V(0x460011A4u, Op::CVT_W_S  , 16,  0,  2,  6,       0, 0x0000000u)  // cvt.w.s $f6,$f2
V(0x460411A8u, Op::MAX_S    , 16,  4,  2,  6,       0, 0x0000000u)  // max.s $f6,$f2,$f4
V(0x460411A9u, Op::MIN_S    , 16,  4,  2,  6,       0, 0x0000000u)  // min.s $f6,$f2,$f4
V(0x46020030u, Op::C_F_S    , 16,  2,  0,  0,       0, 0x0000000u)  // c.f.s $f0,$f2
V(0x46020032u, Op::C_EQ_S   , 16,  2,  0,  0,       0, 0x0000000u)  // c.eq.s $f0,$f2
V(0x46020034u, Op::C_LT_S   , 16,  2,  0,  0,       0, 0x0000000u)  // c.lt.s $f0,$f2 (0x46020034)
V(0x46020036u, Op::C_LE_S   , 16,  2,  0,  0,       0, 0x0000000u)  // c.le.s $f0,$f2
V(0x46800020u, Op::CVT_S_W  , 20,  0,  0,  0,       0, 0x0000000u)  // cvt.s.w $f0,$f0 (0x46800020, fmt W)
V(0x468063A0u, Op::CVT_S_W  , 20,  0, 12, 14,       0, 0x0000000u)  // cvt.s.w $f14,$f12

// ---- COP2 (op 0x12): transfers by rs; macro ops have bit 25 set, dest 24..21, ft/fs/fd, funct
V(0x48220800u, Op::QMFC2    ,  1,  2,  1,  0,       0, 0x0000000u)  // qmfc2 $v0,vf1 (0x48220800)
V(0x48220801u, Op::QMFC2    ,  1,  2,  1,  0,       0, 0x0000000u)  // qmfc2.i $v0,vf1 (interlock bit 0)
V(0x48420800u, Op::CFC2     ,  2,  2,  1,  0,       0, 0x0000000u)  // cfc2 $v0,vi1
V(0x48A20800u, Op::QMTC2    ,  5,  2,  1,  0,       0, 0x0000000u)  // qmtc2 $v0,vf1
V(0x48C20800u, Op::CTC2     ,  6,  2,  1,  0,       0, 0x0000000u)  // ctc2 $v0,vi1 (0x48C20800)
V(0x49000002u, Op::BC2F     ,  8,  0,  0,  0,       2, 0x0000000u)  // bc2f +2
V(0x49010002u, Op::BC2T     ,  8,  1,  0,  0,       2, 0x0000000u)  // bc2t +2
V(0x4902FFFFu, Op::BC2FL    ,  8,  2, 31, 31,      -1, 0x0000000u)  // bc2fl -1
V(0x4903FFFFu, Op::BC2TL    ,  8,  3, 31, 31,      -1, 0x0000000u)  // bc2tl -1

// ---- COP2 macro special1 (funct 0x00..0x3B); bc = funct bits 1..0
V(0x4BE31040u, Op::VADDbc   , 31,  3,  2,  1,       0, 0x0000000u)  // vaddx.xyzw vf1,vf2,vf3x (bc=x)
V(0x4BE31043u, Op::VADDbc   , 31,  3,  2,  1,       0, 0x0000000u)  // vaddw.xyzw vf1,vf2,vf3w (bc=w)
V(0x4B031045u, Op::VSUBbc   , 24,  3,  2,  1,       0, 0x0000000u)  // vsuby.x vf1,vf2,vf3y
V(0x4BE3104Au, Op::VMADDbc  , 31,  3,  2,  1,       0, 0x0000000u)  // vmaddz.xyzw vf1,vf2,vf3z
V(0x4BE3104Du, Op::VMSUBbc  , 31,  3,  2,  1,       0, 0x0000000u)  // vmsuby.xyzw vf1,vf2,vf3y
V(0x4BE31050u, Op::VMAXbc   , 31,  3,  2,  1,       0, 0x0000000u)  // vmaxx.xyzw vf1,vf2,vf3x
V(0x4BE31057u, Op::VMINIbc  , 31,  3,  2,  1,       0, 0x0000000u)  // vminiw.xyzw vf1,vf2,vf3w
V(0x4BE31058u, Op::VMULbc   , 31,  3,  2,  1,       0, 0x0000000u)  // vmulx.xyzw vf1,vf2,vf3x
V(0x4BE3105Bu, Op::VMULbc   , 31,  3,  2,  1,       0, 0x0000000u)  // vmulw.xyzw vf1,vf2,vf3w
V(0x4BE0105Cu, Op::VMULq    , 31,  0,  2,  1,       0, 0x0000000u)  // vmulq.xyzw vf1,vf2,Q
V(0x4BE0105Du, Op::VMAXi    , 31,  0,  2,  1,       0, 0x0000000u)  // vmaxi.xyzw vf1,vf2,I
V(0x4BE0105Eu, Op::VMULi    , 31,  0,  2,  1,       0, 0x0000000u)  // vmuli.xyzw vf1,vf2,I
V(0x4BE0105Fu, Op::VMINIi   , 31,  0,  2,  1,       0, 0x0000000u)  // vminii.xyzw vf1,vf2,I
V(0x4BE01060u, Op::VADDq    , 31,  0,  2,  1,       0, 0x0000000u)  // vaddq.xyzw vf1,vf2,Q
V(0x4BE01061u, Op::VMADDq   , 31,  0,  2,  1,       0, 0x0000000u)  // vmaddq.xyzw vf1,vf2,Q
V(0x4BE01062u, Op::VADDi    , 31,  0,  2,  1,       0, 0x0000000u)  // vaddi.xyzw vf1,vf2,I
V(0x4BE01063u, Op::VMADDi   , 31,  0,  2,  1,       0, 0x0000000u)  // vmaddi.xyzw vf1,vf2,I
V(0x4BE01064u, Op::VSUBq    , 31,  0,  2,  1,       0, 0x0000000u)  // vsubq.xyzw vf1,vf2,Q
V(0x4BE01065u, Op::VMSUBq   , 31,  0,  2,  1,       0, 0x0000000u)  // vmsubq.xyzw vf1,vf2,Q
V(0x4BE01066u, Op::VSUBi    , 31,  0,  2,  1,       0, 0x0000000u)  // vsubi.xyzw vf1,vf2,I
V(0x4BE01067u, Op::VMSUBi   , 31,  0,  2,  1,       0, 0x0000000u)  // vmsubi.xyzw vf1,vf2,I
V(0x4BE31068u, Op::VADD     , 31,  3,  2,  1,       0, 0x0000000u)  // vadd.xyzw vf1,vf2,vf3 (0x4BE31068)
V(0x4A231068u, Op::VADD     , 17,  3,  2,  1,       0, 0x0000000u)  // vadd.w vf1,vf2,vf3 (dest = w only)
V(0x4BE31069u, Op::VMADD    , 31,  3,  2,  1,       0, 0x0000000u)  // vmadd.xyzw vf1,vf2,vf3
V(0x4BE3106Au, Op::VMUL     , 31,  3,  2,  1,       0, 0x0000000u)  // vmul.xyzw vf1,vf2,vf3
V(0x4BE3106Bu, Op::VMAX     , 31,  3,  2,  1,       0, 0x0000000u)  // vmax.xyzw vf1,vf2,vf3
V(0x4BE3106Cu, Op::VSUB     , 31,  3,  2,  1,       0, 0x0000000u)  // vsub.xyzw vf1,vf2,vf3
V(0x4BE3106Du, Op::VMSUB    , 31,  3,  2,  1,       0, 0x0000000u)  // vmsub.xyzw vf1,vf2,vf3
V(0x4BC3106Eu, Op::VOPMSUB  , 30,  3,  2,  1,       0, 0x0000000u)  // vopmsub.xyz vf1,vf2,vf3
V(0x4BE3106Fu, Op::VMINI    , 31,  3,  2,  1,       0, 0x0000000u)  // vmini.xyzw vf1,vf2,vf3
V(0x4A031070u, Op::VIADD    , 16,  3,  2,  1,       0, 0x0000000u)  // viadd vi1,vi2,vi3 (id=fd, is=fs, it=ft)
V(0x4A031071u, Op::VISUB    , 16,  3,  2,  1,       0, 0x0000000u)  // visub vi1,vi2,vi3
V(0x4A031172u, Op::VIADDI   , 16,  3,  2,  5,       5, 0x0000000u)  // viaddi vi3,vi2,5 (imm5 = bits 10..6)
V(0x4A0317F2u, Op::VIADDI   , 16,  3,  2, 31,      -1, 0x0000000u)  // viaddi vi3,vi2,-1 (imm5 sign-extended)
V(0x4A031074u, Op::VIAND    , 16,  3,  2,  1,       0, 0x0000000u)  // viand vi1,vi2,vi3
V(0x4A031075u, Op::VIOR     , 16,  3,  2,  1,       0, 0x0000000u)  // vior vi1,vi2,vi3
V(0x4A004038u, Op::VCALLMS  , 16,  0,  8,  0,     256, 0x0000000u)  // vcallms 0x800 (imm15 = 0x100 in bits 20..6)
V(0x4A1FFFF8u, Op::VCALLMS  , 16, 31, 31, 31,   32767, 0x0000000u)  // vcallms with all imm15 bits set
V(0x4A00D839u, Op::VCALLMSR , 16,  0, 27,  0,       0, 0x0000000u)  // vcallmsr vi27

// ---- COP2 macro special2 (funct 0x3C..0x3F, index = fd<<2 | funct&3)
V(0x4BE3103Cu, Op::VADDAbc  , 31,  3,  2,  0,       0, 0x0000000u)  // vaddax.xyzw ACC,vf2,vf3x
V(0x4BE3107Eu, Op::VSUBAbc  , 31,  3,  2,  1,       0, 0x0000000u)  // vsubaz.xyzw ACC,vf2,vf3z
V(0x4BE310BDu, Op::VMADDAbc , 31,  3,  2,  2,       0, 0x0000000u)  // vmadday.xyzw ACC,vf2,vf3y
V(0x4BE310FFu, Op::VMSUBAbc , 31,  3,  2,  3,       0, 0x0000000u)  // vmsubaw.xyzw ACC,vf2,vf3w
V(0x4BE3113Cu, Op::VITOF0   , 31,  3,  2,  4,       0, 0x0000000u)  // vitof0.xyzw vf3,vf2
V(0x4BE3113Du, Op::VITOF4   , 31,  3,  2,  4,       0, 0x0000000u)  // vitof4.xyzw vf3,vf2
V(0x4BE3113Eu, Op::VITOF12  , 31,  3,  2,  4,       0, 0x0000000u)  // vitof12.xyzw vf3,vf2
V(0x4BE3113Fu, Op::VITOF15  , 31,  3,  2,  4,       0, 0x0000000u)  // vitof15.xyzw vf3,vf2
V(0x4BE3117Cu, Op::VFTOI0   , 31,  3,  2,  5,       0, 0x0000000u)  // vftoi0.xyzw vf3,vf2
V(0x4BE3117Du, Op::VFTOI4   , 31,  3,  2,  5,       0, 0x0000000u)  // vftoi4.xyzw vf3,vf2
V(0x4BE3117Eu, Op::VFTOI12  , 31,  3,  2,  5,       0, 0x0000000u)  // vftoi12.xyzw vf3,vf2
V(0x4BE3117Fu, Op::VFTOI15  , 31,  3,  2,  5,       0, 0x0000000u)  // vftoi15.xyzw vf3,vf2
V(0x4BE311BCu, Op::VMULAbc  , 31,  3,  2,  6,       0, 0x0000000u)  // vmulax.xyzw ACC,vf2,vf3x
V(0x4BE011FCu, Op::VMULAq   , 31,  0,  2,  7,       0, 0x0000000u)  // vmulaq.xyzw ACC,vf2,Q
V(0x4BE311FDu, Op::VABS     , 31,  3,  2,  7,       0, 0x0000000u)  // vabs.xyzw vf3,vf2
V(0x4BE011FEu, Op::VMULAi   , 31,  0,  2,  7,       0, 0x0000000u)  // vmulai.xyzw ACC,vf2,I
V(0x4BC311FFu, Op::VCLIP    , 30,  3,  2,  7,       0, 0x0000000u)  // vclipw.xyz vf2,vf3w
V(0x4BE0123Cu, Op::VADDAq   , 31,  0,  2,  8,       0, 0x0000000u)  // vaddaq.xyzw ACC,vf2,Q
V(0x4BE0123Du, Op::VMADDAq  , 31,  0,  2,  8,       0, 0x0000000u)  // vmaddaq.xyzw ACC,vf2,Q
V(0x4BE0123Eu, Op::VADDAi   , 31,  0,  2,  8,       0, 0x0000000u)  // vaddai.xyzw ACC,vf2,I
V(0x4BE0123Fu, Op::VMADDAi  , 31,  0,  2,  8,       0, 0x0000000u)  // vmaddai.xyzw ACC,vf2,I
V(0x4BE0127Cu, Op::VSUBAq   , 31,  0,  2,  9,       0, 0x0000000u)  // vsubaq.xyzw ACC,vf2,Q
V(0x4BE0127Du, Op::VMSUBAq  , 31,  0,  2,  9,       0, 0x0000000u)  // vmsubaq.xyzw ACC,vf2,Q
V(0x4BE0127Eu, Op::VSUBAi   , 31,  0,  2,  9,       0, 0x0000000u)  // vsubai.xyzw ACC,vf2,I
V(0x4BE0127Fu, Op::VMSUBAi  , 31,  0,  2,  9,       0, 0x0000000u)  // vmsubai.xyzw ACC,vf2,I
V(0x4BE312BCu, Op::VADDA    , 31,  3,  2, 10,       0, 0x0000000u)  // vadda.xyzw ACC,vf2,vf3
V(0x4BE312BDu, Op::VMADDA   , 31,  3,  2, 10,       0, 0x0000000u)  // vmadda.xyzw ACC,vf2,vf3
V(0x4BE312BEu, Op::VMULA    , 31,  3,  2, 10,       0, 0x0000000u)  // vmula.xyzw ACC,vf2,vf3
V(0x4BE312FCu, Op::VSUBA    , 31,  3,  2, 11,       0, 0x0000000u)  // vsuba.xyzw ACC,vf2,vf3
V(0x4BE312FDu, Op::VMSUBA   , 31,  3,  2, 11,       0, 0x0000000u)  // vmsuba.xyzw ACC,vf2,vf3
V(0x4BC312FEu, Op::VOPMULA  , 30,  3,  2, 11,       0, 0x0000000u)  // vopmula.xyz ACC,vf2,vf3
V(0x4A0002FFu, Op::VNOP     , 16,  0,  0, 11,       0, 0x0000000u)  // vnop (0x4A0002FF)
V(0x4BE3133Cu, Op::VMOVE    , 31,  3,  2, 12,       0, 0x0000000u)  // vmove.xyzw vf3,vf2
V(0x4BE3133Du, Op::VMR32    , 31,  3,  2, 12,       0, 0x0000000u)  // vmr32.xyzw vf3,vf2
V(0x4BE3137Cu, Op::VLQI     , 31,  3,  2, 13,       0, 0x0000000u)  // vlqi.xyzw vf3,(vi2++)
V(0x4BE3137Du, Op::VSQI     , 31,  3,  2, 13,       0, 0x0000000u)  // vsqi.xyzw vf2,(vi3++)
V(0x4BE3137Eu, Op::VLQD     , 31,  3,  2, 13,       0, 0x0000000u)  // vlqd.xyzw vf3,(--vi2)
V(0x4BE3137Fu, Op::VSQD     , 31,  3,  2, 13,       0, 0x0000000u)  // vsqd.xyzw vf2,(--vi3)
V(0x4B2313BCu, Op::VDIV     , 25,  3,  2, 14,       0, 0x0000000u)  // vdiv Q,vf2y,vf3z (fsf=1 bits 22..21, ftf=2 bits 24..23)
V(0x4B8303BDu, Op::VSQRT    , 28,  3,  0, 14,       0, 0x0000000u)  // vsqrt Q,vf3w (ftf=3)
V(0x4A0313BEu, Op::VRSQRT   , 16,  3,  2, 14,       0, 0x0000000u)  // vrsqrt Q,vf2x,vf3x
V(0x4A0003BFu, Op::VWAITQ   , 16,  0,  0, 14,       0, 0x0000000u)  // vwaitq (0x4A0003BF)
V(0x4A4313FCu, Op::VMTIR    , 18,  3,  2, 15,       0, 0x0000000u)  // vmtir vi3,vf2z (fsf=2)
V(0x4BE313FDu, Op::VMFIR    , 31,  3,  2, 15,       0, 0x0000000u)  // vmfir.xyzw vf3,vi2
V(0x4B0313FEu, Op::VILWR    , 24,  3,  2, 15,       0, 0x0000000u)  // vilwr.x vi3,(vi2)
V(0x4B0313FFu, Op::VISWR    , 24,  3,  2, 15,       0, 0x0000000u)  // viswr.x vi3,(vi2)
V(0x4BE3043Cu, Op::VRNEXT   , 31,  3,  0, 16,       0, 0x0000000u)  // vrnext.xyzw vf3,R
V(0x4BE3043Du, Op::VRGET    , 31,  3,  0, 16,       0, 0x0000000u)  // vrget.xyzw vf3,R
V(0x4A00143Eu, Op::VRINIT   , 16,  0,  2, 16,       0, 0x0000000u)  // vrinit R,vf2x
V(0x4A00143Fu, Op::VRXOR    , 16,  0,  2, 16,       0, 0x0000000u)  // vrxor R,vf2x

// ---- MMI (op 0x1C): funct bits 5..0; MMI0 0x08 / MMI2 0x09 / MMI1 0x28 / MMI3 0x29 sub-select on sa (bits 10..6)
V(0x70851000u, Op::MADD     ,  4,  5,  2,  0,       0, 0x0000000u)  // madd $v0,$a0,$a1
V(0x70850001u, Op::MADDU    ,  4,  5,  0,  0,       0, 0x0000000u)  // maddu $a0,$a1
V(0x70801004u, Op::PLZCW    ,  4,  0,  2,  0,       0, 0x0000000u)  // plzcw $v0,$a0
V(0x70001010u, Op::MFHI1    ,  0,  0,  2,  0,       0, 0x0000000u)  // mfhi1 $v0
V(0x70800011u, Op::MTHI1    ,  4,  0,  0,  0,       0, 0x0000000u)  // mthi1 $a0
V(0x70001012u, Op::MFLO1    ,  0,  0,  2,  0,       0, 0x0000000u)  // mflo1 $v0
V(0x70800013u, Op::MTLO1    ,  4,  0,  0,  0,       0, 0x0000000u)  // mtlo1 $a0
V(0x70851018u, Op::MULT1    ,  4,  5,  2,  0,       0, 0x0000000u)  // mult1 $v0,$a0,$a1
V(0x70850019u, Op::MULTU1   ,  4,  5,  0,  0,       0, 0x0000000u)  // multu1 $a0,$a1
V(0x7085001Au, Op::DIV1     ,  4,  5,  0,  0,       0, 0x0000000u)  // div1 $a0,$a1
V(0x7085001Bu, Op::DIVU1    ,  4,  5,  0,  0,       0, 0x0000000u)  // divu1 $a0,$a1
V(0x70851020u, Op::MADD1    ,  4,  5,  2,  0,       0, 0x0000000u)  // madd1 $v0,$a0,$a1
V(0x70850021u, Op::MADDU1   ,  4,  5,  0,  0,       0, 0x0000000u)  // maddu1 $a0,$a1
V(0x70001030u, Op::PMFHL_LW ,  0,  0,  2,  0,       0, 0x0000000u)  // pmfhl.lw $v0 (sa=0)
V(0x70001070u, Op::PMFHL_UW ,  0,  0,  2,  1,       0, 0x0000000u)  // pmfhl.uw $v0 (sa=1)
V(0x700010B0u, Op::PMFHL_SLW,  0,  0,  2,  2,       0, 0x0000000u)  // pmfhl.slw $v0 (sa=2)
V(0x700010F0u, Op::PMFHL_LH ,  0,  0,  2,  3,       0, 0x0000000u)  // pmfhl.lh $v0 (sa=3)
V(0x70001130u, Op::PMFHL_SH ,  0,  0,  2,  4,       0, 0x0000000u)  // pmfhl.sh $v0 (sa=4)
V(0x70800031u, Op::PMTHL_LW ,  4,  0,  0,  0,       0, 0x0000000u)  // pmthl.lw $a0 (sa=0)
V(0x700510F4u, Op::PSLLH    ,  0,  5,  2,  3,       0, 0x0000000u)  // psllh $v0,$a1,3
V(0x700513F6u, Op::PSRLH    ,  0,  5,  2, 15,       0, 0x0000000u)  // psrlh $v0,$a1,15
V(0x70051237u, Op::PSRAH    ,  0,  5,  2,  8,       0, 0x0000000u)  // psrah $v0,$a1,8
V(0x7005107Cu, Op::PSLLW    ,  0,  5,  2,  1,       0, 0x0000000u)  // psllw $v0,$a1,1
V(0x700517FEu, Op::PSRLW    ,  0,  5,  2, 31,       0, 0x0000000u)  // psrlw $v0,$a1,31
V(0x7005143Fu, Op::PSRAW    ,  0,  5,  2, 16,       0, 0x0000000u)  // psraw $v0,$a1,16

// ---- MMI0 (funct 0x08), sub-function in sa
V(0x70851008u, Op::PADDW    ,  4,  5,  2,  0,       0, 0x0000000u)  // paddw $v0,$a0,$a1 (sa=0x00)
V(0x70851048u, Op::PSUBW    ,  4,  5,  2,  1,       0, 0x0000000u)  // psubw $v0,$a0,$a1 (sa=0x01)
V(0x70851088u, Op::PCGTW    ,  4,  5,  2,  2,       0, 0x0000000u)  // pcgtw $v0,$a0,$a1 (sa=0x02)
V(0x708510C8u, Op::PMAXW    ,  4,  5,  2,  3,       0, 0x0000000u)  // pmaxw $v0,$a0,$a1 (sa=0x03)
V(0x70851108u, Op::PADDH    ,  4,  5,  2,  4,       0, 0x0000000u)  // paddh $v0,$a0,$a1 (sa=0x04)
V(0x70851148u, Op::PSUBH    ,  4,  5,  2,  5,       0, 0x0000000u)  // psubh $v0,$a0,$a1 (sa=0x05)
V(0x70851188u, Op::PCGTH    ,  4,  5,  2,  6,       0, 0x0000000u)  // pcgth $v0,$a0,$a1 (sa=0x06)
V(0x708511C8u, Op::PMAXH    ,  4,  5,  2,  7,       0, 0x0000000u)  // pmaxh $v0,$a0,$a1 (sa=0x07)
V(0x70851208u, Op::PADDB    ,  4,  5,  2,  8,       0, 0x0000000u)  // paddb $v0,$a0,$a1 (sa=0x08)
V(0x70851248u, Op::PSUBB    ,  4,  5,  2,  9,       0, 0x0000000u)  // psubb $v0,$a0,$a1 (sa=0x09)
V(0x70851288u, Op::PCGTB    ,  4,  5,  2, 10,       0, 0x0000000u)  // pcgtb $v0,$a0,$a1 (sa=0x0a)
V(0x70851408u, Op::PADDSW   ,  4,  5,  2, 16,       0, 0x0000000u)  // paddsw $v0,$a0,$a1 (sa=0x10)
V(0x70851448u, Op::PSUBSW   ,  4,  5,  2, 17,       0, 0x0000000u)  // psubsw $v0,$a0,$a1 (sa=0x11)
V(0x70851488u, Op::PEXTLW   ,  4,  5,  2, 18,       0, 0x0000000u)  // pextlw $v0,$a0,$a1 (sa=0x12)
V(0x708514C8u, Op::PPACW    ,  4,  5,  2, 19,       0, 0x0000000u)  // ppacw $v0,$a0,$a1 (sa=0x13)
V(0x70851508u, Op::PADDSH   ,  4,  5,  2, 20,       0, 0x0000000u)  // paddsh $v0,$a0,$a1 (sa=0x14)
V(0x70851548u, Op::PSUBSH   ,  4,  5,  2, 21,       0, 0x0000000u)  // psubsh $v0,$a0,$a1 (sa=0x15)
V(0x70851588u, Op::PEXTLH   ,  4,  5,  2, 22,       0, 0x0000000u)  // pextlh $v0,$a0,$a1 (sa=0x16)
V(0x708515C8u, Op::PPACH    ,  4,  5,  2, 23,       0, 0x0000000u)  // ppach $v0,$a0,$a1 (sa=0x17)
V(0x70851608u, Op::PADDSB   ,  4,  5,  2, 24,       0, 0x0000000u)  // paddsb $v0,$a0,$a1 (sa=0x18)
V(0x70851648u, Op::PSUBSB   ,  4,  5,  2, 25,       0, 0x0000000u)  // psubsb $v0,$a0,$a1 (sa=0x19)
V(0x70851688u, Op::PEXTLB   ,  4,  5,  2, 26,       0, 0x0000000u)  // pextlb $v0,$a0,$a1 (sa=0x1a)
V(0x708516C8u, Op::PPACB    ,  4,  5,  2, 27,       0, 0x0000000u)  // ppacb $v0,$a0,$a1 (sa=0x1b)
V(0x70051788u, Op::PEXT5    ,  0,  5,  2, 30,       0, 0x0000000u)  // pext5 $v0,$a1 (sa=0x1e)
V(0x700517C8u, Op::PPAC5    ,  0,  5,  2, 31,       0, 0x0000000u)  // ppac5 $v0,$a1 (sa=0x1f)

// ---- MMI1 (funct 0x28), sub-function in sa
V(0x70051068u, Op::PABSW    ,  0,  5,  2,  1,       0, 0x0000000u)  // pabsw $v0,$a1
V(0x708510A8u, Op::PCEQW    ,  4,  5,  2,  2,       0, 0x0000000u)  // pceqw $v0,$a0,$a1 (sa=0x02)
V(0x708510E8u, Op::PMINW    ,  4,  5,  2,  3,       0, 0x0000000u)  // pminw $v0,$a0,$a1 (sa=0x03)
V(0x70851128u, Op::PADSBH   ,  4,  5,  2,  4,       0, 0x0000000u)  // padsbh $v0,$a0,$a1 (sa=0x04)
V(0x70051168u, Op::PABSH    ,  0,  5,  2,  5,       0, 0x0000000u)  // pabsh $v0,$a1
V(0x708511A8u, Op::PCEQH    ,  4,  5,  2,  6,       0, 0x0000000u)  // pceqh $v0,$a0,$a1 (sa=0x06)
V(0x708511E8u, Op::PMINH    ,  4,  5,  2,  7,       0, 0x0000000u)  // pminh $v0,$a0,$a1 (sa=0x07)
V(0x708512A8u, Op::PCEQB    ,  4,  5,  2, 10,       0, 0x0000000u)  // pceqb $v0,$a0,$a1 (sa=0x0a)
V(0x70851428u, Op::PADDUW   ,  4,  5,  2, 16,       0, 0x0000000u)  // padduw $v0,$a0,$a1 (sa=0x10)
V(0x70851468u, Op::PSUBUW   ,  4,  5,  2, 17,       0, 0x0000000u)  // psubuw $v0,$a0,$a1 (sa=0x11)
V(0x708514A8u, Op::PEXTUW   ,  4,  5,  2, 18,       0, 0x0000000u)  // pextuw $v0,$a0,$a1 (sa=0x12)
V(0x70851528u, Op::PADDUH   ,  4,  5,  2, 20,       0, 0x0000000u)  // padduh $v0,$a0,$a1 (sa=0x14)
V(0x70851568u, Op::PSUBUH   ,  4,  5,  2, 21,       0, 0x0000000u)  // psubuh $v0,$a0,$a1 (sa=0x15)
V(0x708515A8u, Op::PEXTUH   ,  4,  5,  2, 22,       0, 0x0000000u)  // pextuh $v0,$a0,$a1 (sa=0x16)
V(0x70851628u, Op::PADDUB   ,  4,  5,  2, 24,       0, 0x0000000u)  // paddub $v0,$a0,$a1 (sa=0x18)
V(0x70851668u, Op::PSUBUB   ,  4,  5,  2, 25,       0, 0x0000000u)  // psubub $v0,$a0,$a1 (sa=0x19)
V(0x708516A8u, Op::PEXTUB   ,  4,  5,  2, 26,       0, 0x0000000u)  // pextub $v0,$a0,$a1 (sa=0x1a)
V(0x708516E8u, Op::QFSRV    ,  4,  5,  2, 27,       0, 0x0000000u)  // qfsrv $v0,$a0,$a1 (sa=0x1b)

// ---- MMI2 (funct 0x09), sub-function in sa
V(0x70851009u, Op::PMADDW   ,  4,  5,  2,  0,       0, 0x0000000u)  // pmaddw $v0,$a0,$a1
V(0x70851089u, Op::PSLLVW   ,  4,  5,  2,  2,       0, 0x0000000u)  // psllvw $v0,$a1,$a0
V(0x708510C9u, Op::PSRLVW   ,  4,  5,  2,  3,       0, 0x0000000u)  // psrlvw $v0,$a1,$a0
V(0x70851109u, Op::PMSUBW   ,  4,  5,  2,  4,       0, 0x0000000u)  // pmsubw $v0,$a0,$a1
V(0x70001209u, Op::PMFHI    ,  0,  0,  2,  8,       0, 0x0000000u)  // pmfhi $v0
V(0x70001249u, Op::PMFLO    ,  0,  0,  2,  9,       0, 0x0000000u)  // pmflo $v0
V(0x70851289u, Op::PINTH    ,  4,  5,  2, 10,       0, 0x0000000u)  // pinth $v0,$a0,$a1
V(0x70851309u, Op::PMULTW   ,  4,  5,  2, 12,       0, 0x0000000u)  // pmultw $v0,$a0,$a1
V(0x70850349u, Op::PDIVW    ,  4,  5,  0, 13,       0, 0x0000000u)  // pdivw $a0,$a1
V(0x70851389u, Op::PCPYLD   ,  4,  5,  2, 14,       0, 0x0000000u)  // pcpyld $v0,$a0,$a1
V(0x70851409u, Op::PMADDH   ,  4,  5,  2, 16,       0, 0x0000000u)  // pmaddh $v0,$a0,$a1
V(0x70851449u, Op::PHMADH   ,  4,  5,  2, 17,       0, 0x0000000u)  // phmadh $v0,$a0,$a1
V(0x70851489u, Op::PAND     ,  4,  5,  2, 18,       0, 0x0000000u)  // pand $v0,$a0,$a1
V(0x708514C9u, Op::PXOR     ,  4,  5,  2, 19,       0, 0x0000000u)  // pxor $v0,$a0,$a1
V(0x70851509u, Op::PMSUBH   ,  4,  5,  2, 20,       0, 0x0000000u)  // pmsubh $v0,$a0,$a1
V(0x70851549u, Op::PHMSBH   ,  4,  5,  2, 21,       0, 0x0000000u)  // phmsbh $v0,$a0,$a1
V(0x70051689u, Op::PEXEH    ,  0,  5,  2, 26,       0, 0x0000000u)  // pexeh $v0,$a1
V(0x700516C9u, Op::PREVH    ,  0,  5,  2, 27,       0, 0x0000000u)  // prevh $v0,$a1
V(0x70851709u, Op::PMULTH   ,  4,  5,  2, 28,       0, 0x0000000u)  // pmulth $v0,$a0,$a1
V(0x70850749u, Op::PDIVBW   ,  4,  5,  0, 29,       0, 0x0000000u)  // pdivbw $a0,$a1
V(0x70051789u, Op::PEXEW    ,  0,  5,  2, 30,       0, 0x0000000u)  // pexew $v0,$a1
V(0x700517C9u, Op::PROT3W   ,  0,  5,  2, 31,       0, 0x0000000u)  // prot3w $v0,$a1

// ---- MMI3 (funct 0x29), sub-function in sa
V(0x70851029u, Op::PMADDUW  ,  4,  5,  2,  0,       0, 0x0000000u)  // pmadduw $v0,$a0,$a1
V(0x708510E9u, Op::PSRAVW   ,  4,  5,  2,  3,       0, 0x0000000u)  // psravw $v0,$a1,$a0
V(0x70800229u, Op::PMTHI    ,  4,  0,  0,  8,       0, 0x0000000u)  // pmthi $a0
V(0x70800269u, Op::PMTLO    ,  4,  0,  0,  9,       0, 0x0000000u)  // pmtlo $a0
V(0x708512A9u, Op::PINTEH   ,  4,  5,  2, 10,       0, 0x0000000u)  // pinteh $v0,$a0,$a1
V(0x70851329u, Op::PMULTUW  ,  4,  5,  2, 12,       0, 0x0000000u)  // pmultuw $v0,$a0,$a1
V(0x70850369u, Op::PDIVUW   ,  4,  5,  0, 13,       0, 0x0000000u)  // pdivuw $a0,$a1
V(0x708513A9u, Op::PCPYUD   ,  4,  5,  2, 14,       0, 0x0000000u)  // pcpyud $v0,$a0,$a1
V(0x708514A9u, Op::POR      ,  4,  5,  2, 18,       0, 0x0000000u)  // por $v0,$a0,$a1
V(0x708514E9u, Op::PNOR     ,  4,  5,  2, 19,       0, 0x0000000u)  // pnor $v0,$a0,$a1
V(0x700516A9u, Op::PEXCH    ,  0,  5,  2, 26,       0, 0x0000000u)  // pexch $v0,$a1
V(0x700516E9u, Op::PCPYH    ,  0,  5,  2, 27,       0, 0x0000000u)  // pcpyh $v0,$a1
V(0x700517A9u, Op::PEXCW    ,  0,  5,  2, 30,       0, 0x0000000u)  // pexcw $v0,$a1
// clang-format on
