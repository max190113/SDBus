/* mps2-an385（Cortex-M3）最小 BSP —— qemu-system-arm 上跑 SDBus 裸机用例
 *
 * 向量表 + Reset（.data 拷贝 / .bss 清零 / semihosting 初始化 → main →
 * exit）+ SysTick 转发到 sdbus_mcu_systick_isr 与测试钩子。
 * stdio/exit 经 newlib rdimon 走 semihosting：printf 输出到宿主终端，
 * exit(n) 让 qemu 以 n?1:0 退出 → ctest 直接判定。 */
#include <stdint.h>
#include <stdlib.h>

extern int  main(void);
extern void initialise_monitor_handles(void);
extern void sdbus_mcu_systick_isr(void);

extern uint32_t _estack, _sidata, _sdata, _edata, _sbss, _ebss;

void (*volatile bsp_tick_hook)(void);   /* 测试在 SysTick 中断里的读者入口 */

void Reset_Handler(void)
{
    for (uint32_t *s = &_sidata, *d = &_sdata; d < &_edata;) *d++ = *s++;
    for (uint32_t* d = &_sbss; d < &_ebss;) *d++ = 0;
    initialise_monitor_handles();
    exit(main());
}

static void Fault_Handler(void) { _Exit(3); }   /* semihosting 退出，不挂死 ctest */

/* -nostartfiles 无 crti/crtn：newlib exit 路径引用 _init/_fini，纯 C 无需构造/析构 */
void _init(void) {}
void _fini(void) {}

void SysTick_Handler(void)
{
    sdbus_mcu_systick_isr();
    void (*h)(void) = bsp_tick_hook;
    if (h) h();
}

__attribute__((section(".isr_vector"), used))
static void (* const g_vectors[16])(void) = {
    (void (*)(void))(uintptr_t)&_estack,
    Reset_Handler,
    Fault_Handler,     /* NMI */
    Fault_Handler,     /* HardFault */
    Fault_Handler,     /* MemManage */
    Fault_Handler,     /* BusFault */
    Fault_Handler,     /* UsageFault */
    0, 0, 0, 0,
    Fault_Handler,     /* SVCall */
    Fault_Handler,     /* DebugMon */
    0,
    Fault_Handler,     /* PendSV */
    SysTick_Handler,
};
