/* mps2-an385：SSRAM1 0x00000000 4MiB（代码/只读，向量表在 0）
 *             SSRAM2/3 0x20000000 4MiB（数据/栈） */
MEMORY
{
    CODE (rx)  : ORIGIN = 0x00000000, LENGTH = 4M
    RAM  (rwx) : ORIGIN = 0x20000000, LENGTH = 4M
}

ENTRY(Reset_Handler)
_estack = ORIGIN(RAM) + LENGTH(RAM);

SECTIONS
{
    .text :
    {
        KEEP(*(.isr_vector))
        *(.text*)
        *(.rodata*)
        . = ALIGN(4);
    } > CODE

    .ARM.exidx : { *(.ARM.exidx*) } > CODE

    _sidata = LOADADDR(.data);
    .data : ALIGN(8)
    {
        _sdata = .;
        *(.data*)
        . = ALIGN(8);
        _edata = .;
    } > RAM AT > CODE

    .bss (NOLOAD) : ALIGN(8)
    {
        _sbss = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(8);
        _ebss = .;
    } > RAM

    end = .;        /* newlib _sbrk 堆起点（向栈顶生长） */
    PROVIDE(_end = .);
}
