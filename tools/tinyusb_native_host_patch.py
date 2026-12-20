"""Fail-closed native RP2040 HCD sequence fix for explicit USB2DB15 builds."""


def patch_native_host_sequence(source: str) -> str:
    marker = '#include "rp2040_native_host_seq_recovery.h"'
    if marker in source:
        return source
    replacements = [
        ('static void __tusb_irq_path_func(_handle_buff_status_bit)',
         marker + '\n\nstatic void __tusb_irq_path_func(_handle_buff_status_bit)'),
        ('  // EP may have been stalled?\n  assert(ep->active);',
         '  // A cancelled EPX cannot publish a late success as well as failure.\n'
         '  if (ep == &epx && reflex_epx_seq_pending) return;\n'
         '  // EP may have been stalled?\n  assert(ep->active);'),
        ('    hw_trans_complete();',
         '    if (!reflex_epx_seq_pending) hw_trans_complete();'),
        ('''    usb_hw_clear->sie_status = USB_SIE_STATUS_DATA_SEQ_ERROR_BITS;
    TU_LOG(3, "  Seq Error: [0] = 0x%04u  [1] = 0x%04x\\r\\n",
           tu_u32_low16(*epx.buffer_control),
           tu_u32_high16(*epx.buffer_control));
    panic("Data Seq Error \\n");''',
         '''    handled |= USB_INTS_ERROR_DATA_SEQ_BITS;
    reflex_epx_sequence_error();'''),
        ('  if ( status ^ handled )',
         '''  if (status & USB_INTS_HOST_SOF_BITS) {
    handled |= USB_INTS_HOST_SOF_BITS;
    (void)usb_hw->sof_rd;
    reflex_epx_sequence_service();
  }

  if ( status ^ handled )'''),
        ('  // Reset any previous state\n  rp2040_usb_init();',
         '  // Reset any previous state\n  reflex_epx_seq_pending = false;\n'
         '  reflex_epx_seq_owns_sof = false;\n  rp2040_usb_init();'),
        ('  // reset epx if it is currently active with unplugged device',
         '  reflex_epx_sequence_cancel(dev_addr);\n\n'
         '  // reset epx if it is currently active with unplugged device'),
    ]
    for index, (before, after) in enumerate(replacements):
        if source.count(before) != 1:
            raise ValueError(f"Native HCD sequence patch anchor {index} missing or ambiguous")
        source = source.replace(before, after, 1)
    return source
