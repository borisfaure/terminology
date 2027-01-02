#include "private.h"
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <assert.h>

#include "private.h"
#include <Elementary.h>
#include "config.h"
#include "termpty.h"
#include "termptyops.h"
#include "termptystatus.h"
#include "backlog.h"
#include "utf8.h"
#include "simd/simd.h"
#include "termiointernals.h"
#include "tytest.h"
#include "unit_tests.h"
#include "tytest_common.h"

#include "md5.h"
#if defined(HAVE_TYMUX)
#include "tytest_tymux.h"
#endif

int _log_domain = -1;

/* {{{ Unit tests */

static struct {
     const char *name;
     tytest_func func;
} _tytests[] = {
       { "dummy", tytest_dummy },
       { "write_hook", tytest_write_hook},
       { "paste_write", tytest_paste_write},
       { "backlog_long_wrap", tytest_backlog_long_wrap},
       { "backlog_append_fail", tytest_backlog_append_fail},
       { "backlog_clear_ids", tytest_backlog_clear_ids},
       { "backlog_view_head_only", tytest_backlog_view_head_only},
       { "backlog_view_bottom_head_only", tytest_backlog_view_bottom_head_only},
       { "backlog_view_active_short_head", tytest_backlog_view_active_short_head},
       { "backlog_view_quiet_releases", tytest_backlog_view_quiet_releases},
       { "backlog_view_quiet_resize", tytest_backlog_view_quiet_resize},
       { "backlog_view_restoring_reads", tytest_backlog_view_restoring_reads},
       { "backlog_view_quiet_head_sealed", tytest_backlog_view_quiet_head_sealed},
       { "backlog_view_busy_unread", tytest_backlog_view_busy_unread},
       { "backlog_view_focus_in_restores", tytest_backlog_view_focus_in_restores},
       { "backlog_view_daemon_short_head", tytest_backlog_view_daemon_short_head},
       { "backlog_focus_kept", tytest_backlog_focus_kept},
       { "backlog_wide_entry_rows", tytest_backlog_wide_entry_rows},
       { "backlog_wide_entry_edges", tytest_backlog_wide_entry_edges},
       { "backlog_external", tytest_backlog_external},
       { "backlog_store_termpty", tytest_backlog_store_termpty},
       { "termpty_store_basic", tytest_termpty_store_basic},
       { "termpty_store_resize_no_dup", tytest_termpty_store_resize_no_dup},
       { "termpty_store_scrollback_change", tytest_termpty_store_scrollback_change},
       { "termpty_store_links", tytest_termpty_store_links},
       { "backlog_window", tytest_backlog_window},
       { "simd_parity", tytest_simd_parity},
       { "rgb_to_palette", tytest_rgb_to_palette},
       { "colors_is_dark", tytest_colors_is_dark},
       { "termatt_layout", tytest_termatt_layout},
       { "cell_is_empty_rgb", tytest_cell_is_empty_rgb},
#if defined(HAVE_TEXTGRID_RGB)
       { "truecolor_render", tytest_truecolor_render},
#endif
       { "block_render_idle", tytest_block_render_idle},
       { "cursor_focus_signals", tytest_cursor_focus_signals},
       { "cursor_blink_left", tytest_cursor_blink_left},
       { "link_hover_follow", tytest_link_hover_follow},
       { "selection_scroll_speed", tytest_selection_scroll_speed},
       { "selection_scroll_backlog_top", tytest_selection_scroll_backlog_top},
       { "block_row_shifts", tytest_block_row_shifts},
       { "block_region_scrolls", tytest_block_region_scrolls},
       { "sb_add", tytest_sb_add},
       { "sb_prepend", tytest_sb_prepend},
       { "sb_skip", tytest_sb_skip},
       { "sb_lskip_reuse", tytest_sb_lskip_reuse},
       { "sb_trim", tytest_sb_trim},
       { "sb_gap", tytest_sb_gap},
       { "sb_steal", tytest_sb_steal},
       { "color_parse_hex", tytest_color_parse_hex},
       { "color_parse_2hex", tytest_color_parse_2hex},
       { "color_parse_sharp", tytest_color_parse_sharp},
       { "color_parse_uint8", tytest_color_parse_uint8},
       { "color_parse_edc", tytest_color_parse_edc},
       { "color_parse_css_rgb", tytest_color_parse_css_rgb},
       { "color_parse_css_hsl", tytest_color_parse_css_hsl},
       { "extn_matching", tytest_extn_matching},
       { "base64", tytest_base64},
       { "base64_stream", tytest_base64_stream},
       { "shell_quote", tytest_shell_quote},
       { "sync_frame_coherence", tytest_sync_frame_coherence},
       { "sync_watchdog_teardown", tytest_sync_watchdog_teardown},
       { "sync_nested", tytest_sync_nested},
       { "sync_resize", tytest_sync_resize},
       { "altscreen_resize_keeps_content", tytest_altscreen_resize_keeps_content},
       { "sync_soft_reset", tytest_sync_soft_reset},
       { "sync_change_cb_coalesced", tytest_sync_change_cb_coalesced},
       { "sync_change_cb_watchdog", tytest_sync_change_cb_watchdog},
       { "sync_change_cb_altscreen", tytest_sync_change_cb_altscreen},
       { "hl_links_free_full", tytest_hl_links_free_full},
       { "hl_links_exhausted", tytest_hl_links_exhausted},
       { "termpty_read_error", tytest_termpty_read_error},
       { "osc8_no_leak", tytest_osc8_no_leak},
       { "links_reset", tytest_links_reset},
       { "resize_wrapped_link", tytest_resize_wrapped_link},
       { "resize_screen_link_refs", tytest_resize_screen_link_refs},
       { "resize_screen_block_refs", tytest_resize_screen_block_refs},
       { "resize_screen2_link_refs", tytest_resize_screen2_link_refs},
       { "backlog_block_refs", tytest_backlog_block_refs},
       { "termpty_free_backlog_block", tytest_termpty_free_backlog_block},
       { "backlog_row_get_args", tytest_backlog_row_get_args},
       { "percent_decode", tytest_percent_decode},
       { "sgr_58_no_leak", tytest_sgr_58_no_leak},
       { "xmodkeys_set", tytest_xmodkeys_set},
       { "xmodkeys_query", tytest_xmodkeys_query},
       { "xmodkeys_reset", tytest_xmodkeys_reset},
       { "xtgettcap", tytest_xtgettcap},
       { "tcap_table_sorted", tytest_tcap_table_sorted},
       { "notify_gated", tytest_notify_gated},
       { "osc9_notify", tytest_osc9_notify},
       { "osc9_progress", tytest_osc9_progress},
       { "osc9_progress_cb", tytest_osc9_progress_cb},
       { "program_status_parse", tytest_program_status_parse},
       { "program_status_summary", tytest_program_status_summary},
       { "program_status_exit", tytest_program_status_exit},
       { "notify_meta_parse", tytest_notify_meta_parse},
       { "notify_pending_cap", tytest_notify_pending_cap},
       { "notify_query_gated", tytest_notify_query_gated},
       { "notify_text_append", tytest_notify_text_append},
       { "notify_occasion", tytest_notify_occasion},
       { "decrqss_invalid", tytest_decrqss_invalid},
       { "decrqss_sgr", tytest_decrqss_sgr},
       { "decrqss_settings", tytest_decrqss_settings},
       { "decrqm", tytest_decrqm},
       { "kam", tytest_kam},
       { "decarm", tytest_decarm},
       { "pty_winsize", tytest_pty_winsize},
       { "xtwinops_report", tytest_xtwinops_report},
       { "color_scheme_notify", tytest_color_scheme_notify},
       { "kitty_kbd_query", tytest_kitty_kbd_query},
       { "kitty_kbd_stack", tytest_kitty_kbd_stack},
       { "keyin_legacy", tytest_keyin_legacy},
       { "keyin_modify_other_keys", tytest_keyin_modify_other_keys},
       { "keyin_modify_other_keys_level1", tytest_keyin_modify_other_keys_level1},
       { "keyin_backspace", tytest_keyin_backspace},
       { "keyin_keypad", tytest_keyin_keypad},
       { "keyin_keysyms", tytest_keyin_keysyms},
       { "keyin_kitty_disambiguate", tytest_keyin_kitty_disambiguate},
       { "keyin_kitty_alternates", tytest_keyin_kitty_alternates},
       { "keyin_kitty_events", tytest_keyin_kitty_events},
       { "keyin_kitty_all_keys", tytest_keyin_kitty_all_keys},
       { "keyin_kitty_text", tytest_keyin_kitty_text},
       { "keyin_pressed", tytest_keyin_pressed},
       { "config_erase_is_del_upgrade", tytest_config_erase_is_del_upgrade},
       { "config_selection_read_upgrade", tytest_config_selection_read_upgrade},
       { "config_cursor_blink_timeout_upgrade", tytest_config_cursor_blink_timeout_upgrade},
       { "vs16_regression_no_scroll", tytest_vs16_regression_no_scroll},
       { "vs16_bare_narrow", tytest_vs16_bare_narrow},
       { "vs16_widens_one_call", tytest_vs16_widens_one_call},
       { "vs16_widens_split_calls", tytest_vs16_widens_split_calls},
       { "vs16_no_room_no_wrap", tytest_vs16_no_room_no_wrap},
       { "vs16_base_table_unaffected", tytest_vs16_base_table_unaffected},
       { "vs16_guard_invalidated_by_cursor_move", tytest_vs16_guard_invalidated_by_cursor_move},
       { "vs16_cjk_ambiguous_wide", tytest_vs16_cjk_ambiguous_wide},
       { "vs16_guard_invalidated_by_ht", tytest_vs16_guard_invalidated_by_ht},
       { "vs16_guard_invalidated_by_decom", tytest_vs16_guard_invalidated_by_decom},
       { "vs16_guard_invalidated_by_decstbm", tytest_vs16_guard_invalidated_by_decstbm},
       { "vs16_guard_invalidated_by_decrc", tytest_vs16_guard_invalidated_by_decrc},
       { "osc52_read_gate", tytest_osc52_read_gate},
       { "osc52_read_ask", tytest_osc52_read_ask},
       { "osc52_long_max", tytest_osc52_long_max},
       { "ty_escape_max", tytest_ty_escape_max},
       { "osc_arg_get", tytest_osc_arg_get},
       { "osc_color_reset", tytest_osc_color_reset},
       { "osc_color_name", tytest_osc_color_name},
       { "xterm_parse_color", tytest_xterm_parse_color},
       { "palette_slots", tytest_palette_slots},
       { "truecolor_cache_generation", tytest_truecolor_cache_generation},
       { "reset", tytest_reset},
       { "decoding_errors", tytest_decoding_errors},
       { "osc22_pointer", tytest_osc22_pointer},
       { "xtsave_modes", tytest_xtsave_modes},
       { "fuzz_header", tytest_fuzz_header},
       { "fuzz_resize_max", tytest_fuzz_resize_max},
       { "backlog_store_pages", tytest_backlog_store_pages},
       { "backlog_store_evict", tytest_backlog_store_evict},
       { "backlog_store_map", tytest_backlog_store_map},
       { "backlog_store_geometry", tytest_backlog_store_geometry},
       { "backlog_store_compress", tytest_backlog_store_compress},
       { "backlog_store_compress_skip", tytest_backlog_store_compress_skip},
       { "backlog_store_compress_widths", tytest_backlog_store_compress_widths},
       { "backlog_store_anon", tytest_backlog_store_anon},
       { "backlog_store_held_evict", tytest_backlog_store_held_evict},
       { "backlog_store_pop", tytest_backlog_store_pop},
       { "backlog_store_grow", tytest_backlog_store_grow},
       { "backlog_store_used_size", tytest_backlog_store_used_size},
       { "backlog_store_next_id", tytest_backlog_store_next_id},
       { "backlog_store_links", tytest_backlog_store_links},
       { "backlog_store_blocks", tytest_backlog_store_blocks},
       { "backlog_store_fd_budget", tytest_backlog_store_fd_budget},
       { "backlog_store_page_fd_async", tytest_backlog_store_page_fd_async},
       { "backlog_store_sealed", tytest_backlog_store_sealed},
       { "backlog_store_append_fail", tytest_backlog_store_append_fail},
       { "backlog_store_head_compress", tytest_backlog_store_head_compress},
       { "backlog_store_head_compress_memfd",
         tytest_backlog_store_head_compress_memfd},
       { "backlog_store_head_compressed_append",
         tytest_backlog_store_head_compressed_append},
       { "backlog_store_head_compressed_extend",
         tytest_backlog_store_head_compressed_extend},
       { "backlog_store_head_compressed_pop",
         tytest_backlog_store_head_compressed_pop},
       { "backlog_store_head_restore_async",
         tytest_backlog_store_head_restore_async},
       { "backlog_store_head_restore_flood",
         tytest_backlog_store_head_restore_flood},
       { "backlog_store_head_restore_trim",
         tytest_backlog_store_head_restore_trim},
       { "backlog_store_head_restore_request",
         tytest_backlog_store_head_restore_request},
       { "backlog_store_head_restore_extend",
         tytest_backlog_store_head_restore_extend},
       { "backlog_store_head_restore_free",
         tytest_backlog_store_head_restore_free},
       { "backlog_store_head_restore_sealed",
         tytest_backlog_store_head_restore_sealed},
       { "backlog_store_head_restore_inline",
         tytest_backlog_store_head_restore_inline},
       { "backlog_store_head_compressing_append",
         tytest_backlog_store_head_compressing_append},
       { "backlog_store_head_compressing_grow",
         tytest_backlog_store_head_compressing_grow},
       { "backlog_store_head_compressing_free",
         tytest_backlog_store_head_compressing_free},
       { "backlog_view_sync", tytest_backlog_view_sync},
       { "backlog_view_ring_full", tytest_backlog_view_ring_full},
       { "backlog_view_map_again", tytest_backlog_view_map_again},
       { "backlog_view_map_empty", tytest_backlog_view_map_empty},
       { "backlog_view_local_grow", tytest_backlog_view_local_grow},
       { "backlog_view_entry_beyond_mapping",
         tytest_backlog_view_entry_beyond_mapping},
       { "backlog_view_map_short", tytest_backlog_view_map_short},
       { "backlog_view_map_echo", tytest_backlog_view_map_echo},
       { "backlog_view_pending_evicted", tytest_backlog_view_pending_evicted},
       { "backlog_view_page_refused", tytest_backlog_view_page_refused},
       { "backlog_view_map_head", tytest_backlog_view_map_head},
       { "backlog_view_release", tytest_backlog_view_release},
       { "backlog_view_anchor", tytest_backlog_view_anchor},
       { "backlog_view_head_shrink", tytest_backlog_view_head_shrink},
       { "backlog_view_retract_short", tytest_backlog_view_retract_short},
       { "backlog_view_remote_short_head", tytest_backlog_view_remote_short_head},
       { "backlog_view_local_slide", tytest_backlog_view_local_slide},
       { "backlog_view_local_compressed_read", tytest_backlog_view_local_compressed_read},
       { "backlog_view_link_after_rebuild", tytest_backlog_view_link_after_rebuild},
       { "backlog_view_local_pop_compressed", tytest_backlog_view_local_pop_compressed},
       { "backlog_view_local_grow_moved", tytest_backlog_view_local_grow_moved},
       { "backlog_view_local_prefetch", tytest_backlog_view_local_prefetch},
       { "backlog_view_local_seal_pending", tytest_backlog_view_local_seal_pending},
       { "backlog_view_cell_follow", tytest_backlog_view_cell_follow},
       { "backlog_maintain_wake", tytest_backlog_maintain_wake},
       { "backlog_view_scroll_clamp", tytest_backlog_view_scroll_clamp},
       { "backlog_store_anon_no_fd", tytest_backlog_store_anon_no_fd},
       { "backlog_compress", tytest_backlog_compress},
#if defined(HAVE_TYMUX)
       { "termsrv_name", tytest_termsrv_name},
       { "termsrv_chord_filter", tytest_termsrv_chord_filter},
       { "termsrv_chord_flush", tytest_termsrv_chord_flush},
       { "termsrv_socket_path", tytest_termsrv_socket_path},
       { "termsrv_tymux_dir_ensure", tytest_termsrv_tymux_dir_ensure},
       { "termsrv_daemon_kill", tytest_termsrv_daemon_kill},
       { "termsrv_listen_socket", tytest_termsrv_listen_socket},
       { "termsrv_attach_mode", tytest_termsrv_attach_mode},
       { "termsrv_msg_round_trip", tytest_termsrv_msg_round_trip},
       { "termsrv_msg_invalid", tytest_termsrv_msg_invalid},
       { "termsrv_msg_split", tytest_termsrv_msg_split},
       { "termsrv_msg_send_full", tytest_termsrv_msg_send_full},
       { "termsrv_shm_seqlock", tytest_termsrv_shm_seqlock},
       { "termsrv_attached", tytest_termsrv_attached},
       { "termsrv_attached_extra_fds", tytest_termsrv_attached_extra_fds},
       { "termsrv_cell_layout", tytest_termsrv_cell_layout},
       { "termsrv_backlog_page_fd", tytest_termsrv_backlog_page_fd},
       { "termsrv_backlog_map", tytest_termsrv_backlog_map},
       { "termd_tymux_page_reply_soft_limit", tytest_termd_tymux_page_reply_soft_limit},
       { "termtymux_frame_apply_same_size", tytest_termtymux_frame_apply_same_size},
       { "termtymux_frame_apply_resize", tytest_termtymux_frame_apply_resize},
       { "termtymux_frame_apply_shrink_grow", tytest_termtymux_frame_apply_shrink_grow},
       { "termtymux_frame_read_grow", tytest_termtymux_frame_read_grow},
       { "termtymux_frame_apply_invalid", tytest_termtymux_frame_apply_invalid},
       { "termtymux_modes_apply", tytest_termtymux_modes_apply},
       { "termtymux_input_chunks_send", tytest_termtymux_input_chunks_send},
       { "termtymux_attach_escape_parse", tytest_termtymux_attach_escape_parse},
       { "termtymux_resume_resends_size", tytest_termtymux_resume_resends_size},
       { "termtymux_pause_callback", tytest_termtymux_pause_callback},
       { "termtymux_backlog_external_only", tytest_termtymux_backlog_external_only},
       { "termtymux_backlog_header_checks",
         tytest_termtymux_backlog_header_checks},
       { "termtymux_backlog_unsealed_refused",
         tytest_termtymux_backlog_unsealed_refused},
       { "termtymux_backlog_ring_size", tytest_termtymux_backlog_ring_size},
       { "termtymux_input_action_get", tytest_termtymux_input_action_get},
       { "termtymux_input_filter_long", tytest_termtymux_input_filter_long},
       { "termtymux_end_reason", tytest_termtymux_end_reason},
       { "termtymux_write_hook_detach_shutdown", tytest_termtymux_write_hook_detach_shutdown},
       { "termtymux_title_compose", tytest_termtymux_title_compose},
       { "termtymux_send_partial", tytest_termtymux_send_partial},
       { "termtymux_send_stuck", tytest_termtymux_send_stuck},
       { "termtymux_send_stuck_flush", tytest_termtymux_send_stuck_flush},
       { "termtymux_send_detach_drops_input",
         tytest_termtymux_send_detach_drops_input},
       { "termtymux_send_paste", tytest_termtymux_send_paste},
       { "termtymux_send_control_first",
         tytest_termtymux_send_control_first},
       { "termtymux_send_exit_wins", tytest_termtymux_send_exit_wins},
#endif
       { NULL, NULL},
};

/* Tests that start processes and take seconds: 'tytest all' skips them,
 * the tymux-live meson test names them. */
static const struct {
     const char *name;
     tytest_func func;
} _tytests_live[] = {
#if defined(HAVE_TYMUX)
       { "tymux_live_backlog", tytest_tymux_live_backlog},
       { "tymux_live_pages", tytest_tymux_live_pages},
       { "tymux_live_pages_busy", tytest_tymux_live_pages_busy},
       { "tymux_live_window", tytest_tymux_live_window},
       { "tymux_live_compress", tytest_tymux_live_compress},
       { "tymux_live_resize_no_dup", tytest_tymux_live_resize_no_dup},
       { "tymux_live_clear", tytest_tymux_live_clear},
       { "tymux_live_scrollback_config",
         tytest_tymux_live_scrollback_config},
       { "tymux_live_scrollback_zero", tytest_tymux_live_scrollback_zero},
       { "tymux_live_fd_budget", tytest_tymux_live_fd_budget},
       { "tymux_live_fd_starved", tytest_tymux_live_fd_starved},
       { "tymux_live_page_async", tytest_tymux_live_page_async},
       { "tymux_live_paste", tytest_tymux_live_paste},
       { "tymux_live_pages_read_only", tytest_tymux_live_pages_read_only},
       { "tymux_live_focus_restores", tytest_tymux_live_focus_restores},
#endif
       { NULL, NULL},
};

static int
_run_this_tytest(const char *name, tytest_func func)
{
   int res;
   fprintf(stderr, "\033[0m%s...", name);
   res = func();
   fprintf(stderr, " %s\033[0m\n", res == 0 ? "\033[32m✔" : "\033[31;1m×");
   return res;
}

static tytest_func
_find_tytest(const char *name)
{
   int ntests = (sizeof(_tytests) / sizeof(_tytests[0])) - 1;
   int i;

   for (i = 0; i < ntests; i++)
     {
        if (strcmp(name, _tytests[i].name) == 0)
          return _tytests[i].func;
     }
   for (i = 0; _tytests_live[i].name; i++)
     {
        if (strcmp(name, _tytests_live[i].name) == 0)
          return _tytests_live[i].func;
     }
   return NULL;
}

static int
_run_all_tytests(void)
{
   int ntests = (sizeof(_tytests) / sizeof(_tytests[0])) - 1;
   int i, res = 0;

   for (i = 0; res == 0 && i < ntests; i++)
     res = _run_this_tytest(_tytests[i].name, _tytests[i].func);
   return res;
}

static int
_run_tytests(int argc, char **argv)
{
   int i, res = 0;

   for (i = 1; res == 0 && i < argc; i++)
     {
        if (strncmp(argv[i], "all", strlen("all")) == 0)
          res = _run_all_tytests();
        else
          {
             tytest_func func = _find_tytest(argv[i]);
             if (!func)
               {
                  fprintf(stderr, "can not find test named '%s'\n", argv[i]);
                  return -1;
               }
             res = _run_this_tytest(argv[i], func);
          }
     }
   return res;
}

/* }}} */

/* Frozen copy of the Termatt layout used when these checksums were
 * recorded.
 *
 * _tytest_checksum() hashes terminal state through frozen images of Termatt,
 * Termcell and Term_State, so any change to the fields of those types would
 * invalidate every line of tests/tests.results at once. Hashing through
 * these frozen images instead keeps the byte stream stable: cells are
 * converted to it field by field, so a layout change only shows up in the
 * checksum when it actually changes the terminal state. New fields with no
 * equivalent here are hashed separately, after the image, only when they
 * are set -- the same trick used for the working directory below.
 *
 * The images are never hashed from raw struct memory: every integer is
 * emitted little-endian, byte by byte, so the stream -- and the checksum --
 * is the same on big-endian machines. */
typedef struct tag_tytest_termatt_v1
{
   uint8_t fg, bg;
   unsigned short bold : 1;
   unsigned short faint : 1;
   unsigned short italic : 1;
   unsigned short dblwidth : 1;
   unsigned short underline : 1;
   unsigned short blink : 1;
   unsigned short blink2 : 1;
   unsigned short inverse : 1;
   unsigned short invisible : 1;
   unsigned short strike : 1;
   unsigned short fg256 : 1;
   unsigned short bg256 : 1;
   unsigned short fgintense : 1;
   unsigned short bgintense : 1;
   unsigned short autowrapped : 1;
   unsigned short newline : 1;
   unsigned short fraktur : 1;
   unsigned short framed : 1;
   unsigned short encircled : 1;
   unsigned short overlined : 1;
   unsigned short tab_inserted : 1;
   unsigned short tab_last : 1;
#if defined(SUPPORT_80_132_COLUMNS)
   unsigned short is_80_132_mode_allowed : 1;
   unsigned short bit_padding :  9;
#else
   unsigned short bit_padding : 10;
#endif
   uint16_t       link_id;
} __attribute((__packed__)) tytest_termatt_v1;

typedef struct tag_Term_State_V1 {
    tytest_termatt_v1 att;
    unsigned char charset;
    unsigned char charsetch;
    unsigned char chset[4];
    int           top_margin, bottom_margin;
    int           left_margin, right_margin;
    int           had_cr_x, had_cr_y;
    unsigned int  lr_margins : 1;
    unsigned int  restrict_cursor : 1;
    unsigned int  multibyte : 1;
    unsigned int  alt_kp : 1;
    unsigned int  insert : 1;
    unsigned int  appcursor : 1;
    unsigned int  wrap : 1;
    unsigned int  crlf : 1;
    unsigned int  send_bs : 1;
    unsigned int  kbd_lock : 1;
    unsigned int  reverse : 1;
    unsigned int  no_autorepeat : 1;
    unsigned int  cjk_ambiguous_wide : 1;
    unsigned int  hide_cursor : 1;
    unsigned int  combining_strike : 1;
    unsigned int  sace_rectangular : 1;
    unsigned int  esc_keycode : 1;
    unsigned int  alternate_esc : 1;
    int xmod[XMOD_LAST];
} Term_State_V1;

/* The V1 images have no implicit padding: every field is copied, and the
 * padding bits are memset to zero, which is how they are always left. */
_Static_assert(sizeof(tytest_termatt_v1) == 8, "frozen Termatt layout changed");

static void
_termatt_to_v1(const Termatt *att, tytest_termatt_v1 *v1)
{
   memset(v1, '\0', sizeof(*v1));
   /* An RGB colour does not fit the frozen 8-bit field: zero it here, and
    * whoever hashes the image appends the value separately, tagged. */
   v1->fg = (att->fgrgb) ? 0 : att->fg;
   v1->bg = (att->bgrgb) ? 0 : att->bg;
   v1->bold = att->bold;
   v1->faint = att->faint;
   v1->italic = att->italic;
   v1->dblwidth = att->dblwidth;
   v1->underline = att->underline;
   v1->blink = att->blink;
   v1->blink2 = att->blink2;
   v1->inverse = att->inverse;
   v1->invisible = att->invisible;
   v1->strike = att->strike;
   v1->fg256 = att->fg256;
   v1->bg256 = att->bg256;
   v1->fgintense = att->fgintense;
   v1->bgintense = att->bgintense;
   v1->autowrapped = att->autowrapped;
   v1->newline = att->newline;
   v1->fraktur = att->fraktur;
   v1->framed = att->framed;
   v1->encircled = att->encircled;
   v1->overlined = att->overlined;
   v1->tab_inserted = att->tab_inserted;
   v1->tab_last = att->tab_last;
#if defined(SUPPORT_80_132_COLUMNS)
   v1->is_80_132_mode_allowed = att->is_80_132_mode_allowed;
#endif
   v1->link_id = att->link_id;
}

static void
_termstate_to_v1(const Term_State *ts, Term_State_V1 *v1)
{
   memset(v1, '\0', sizeof(*v1));
   _termatt_to_v1(&ts->att, &v1->att);
   v1->charset = ts->charset;
   v1->charsetch = ts->charsetch;
   memcpy(v1->chset, ts->chset, sizeof(v1->chset));
   v1->top_margin = ts->top_margin;
   v1->bottom_margin = ts->bottom_margin;
   v1->left_margin = ts->left_margin;
   v1->right_margin = ts->right_margin;
   v1->had_cr_x = ts->had_cr_x;
   v1->had_cr_y = ts->had_cr_y;
   v1->lr_margins = ts->lr_margins;
   v1->restrict_cursor = ts->restrict_cursor;
   v1->multibyte = ts->multibyte;
   v1->alt_kp = ts->alt_kp;
   v1->insert = ts->insert;
   v1->appcursor = ts->appcursor;
   v1->wrap = ts->wrap;
   v1->crlf = ts->crlf;
   v1->send_bs = ts->send_bs;
   v1->kbd_lock = ts->kbd_lock;
   v1->reverse = ts->reverse;
   v1->no_autorepeat = ts->no_autorepeat;
   v1->cjk_ambiguous_wide = ts->cjk_ambiguous_wide;
   v1->hide_cursor = ts->hide_cursor;
   v1->combining_strike = ts->combining_strike;
   v1->sace_rectangular = ts->sace_rectangular;
   v1->esc_keycode = ts->esc_keycode;
   v1->alternate_esc = ts->alternate_esc;
   memcpy(v1->xmod, ts->xmod, sizeof(v1->xmod));
}

/* Append the RGB values the frozen image cannot hold, each tagged with its
 * slot ('F' or 'B') and only when set, so that the byte stream is unchanged
 * for every cell that carries a palette colour. */
static void
_termatt_rgb_to_extra(const Termatt *att, unsigned char *extra,
                      size_t *extra_len)
{
   if (att->fgrgb)
     {
        extra[(*extra_len)++] = 'F';
        extra[(*extra_len)++] = (att->fg >> 16) & 0xff;
        extra[(*extra_len)++] = (att->fg >> 8) & 0xff;
        extra[(*extra_len)++] = att->fg & 0xff;
     }
   if (att->bgrgb)
     {
        extra[(*extra_len)++] = 'B';
        extra[(*extra_len)++] = (att->bg >> 16) & 0xff;
        extra[(*extra_len)++] = (att->bg >> 8) & 0xff;
        extra[(*extra_len)++] = att->bg & 0xff;
     }
}

/* Every integer that enters the checksum is emitted byte by byte, in
 * little-endian order, instead of being hashed from raw struct memory:
 * multi-byte fields would otherwise be laid out differently on big-endian
 * machines, and every checksum in tests/tests.results was recorded on a
 * little-endian one. */
static void
_md5_u16le(MD5_CTX *ctx, uint16_t v)
{
   unsigned char b[2];

   b[0] = (unsigned char)(v & 0xff);
   b[1] = (unsigned char)((v >> 8) & 0xff);
   MD5Update(ctx, b, sizeof(b));
}

static void
_md5_u32le(MD5_CTX *ctx, uint32_t v)
{
   unsigned char b[4];
   int i;

   for (i = 0; i < 4; i++)
     b[i] = (unsigned char)((v >> (8 * i)) & 0xff);
   MD5Update(ctx, b, sizeof(b));
}

static void
_md5_u64le(MD5_CTX *ctx, uint64_t v)
{
   unsigned char b[8];
   int i;

   for (i = 0; i < 8; i++)
     b[i] = (unsigned char)((v >> (8 * i)) & 0xff);
   MD5Update(ctx, b, sizeof(b));
}

/* Emit the frozen image of the attributes: fg, bg, the one-bit flags packed
 * LSB-first into two 16-bit units, then the link id -- the byte stream the
 * packed struct image had on the little-endian machine the checksums were
 * recorded on. */
static void
_tytest_termatt_to_md5(MD5_CTX *ctx, const tytest_termatt_v1 *v1)
{
   uint16_t flags;
   uint8_t fg = v1->fg;
   uint8_t bg = v1->bg;

   flags = (uint16_t)(v1->bold | (v1->faint << 1) | (v1->italic << 2) |
                      (v1->dblwidth << 3) | (v1->underline << 4) |
                      (v1->blink << 5) | (v1->blink2 << 6) |
                      (v1->inverse << 7) | (v1->invisible << 8) |
                      (v1->strike << 9) | (v1->fg256 << 10) |
                      (v1->bg256 << 11) | (v1->fgintense << 12) |
                      (v1->bgintense << 13) | (v1->autowrapped << 14) |
                      (v1->newline << 15));
   MD5Update(ctx, &fg, 1);
   MD5Update(ctx, &bg, 1);
   _md5_u16le(ctx, flags);
   flags = (uint16_t)(v1->fraktur | (v1->framed << 1) |
                      (v1->encircled << 2) | (v1->overlined << 3) |
                      (v1->tab_inserted << 4) | (v1->tab_last << 5));
#if defined(SUPPORT_80_132_COLUMNS)
   flags |= (uint16_t)(v1->is_80_132_mode_allowed << 6);
#endif
   _md5_u16le(ctx, flags);
   _md5_u16le(ctx, v1->link_id);
}

/* Emit the frozen image of the terminal state: the attributes, the character
 * set, the margins, the one-bit flags packed LSB-first into one 32-bit unit,
 * then the xmod table. The two zero bytes stand for the padding the frozen
 * struct image carried between chset[] and the margins. */
static void
_tytest_termstate_to_md5(MD5_CTX *ctx, const Term_State_V1 *v1)
{
   static const unsigned char pad[2] = {0, 0};
   uint32_t flags;
   uint8_t charset = v1->charset;
   uint8_t charsetch = v1->charsetch;
   int i;

   _tytest_termatt_to_md5(ctx, &v1->att);
   MD5Update(ctx, &charset, 1);
   MD5Update(ctx, &charsetch, 1);
   MD5Update(ctx, (unsigned char const*)v1->chset, sizeof(v1->chset));
   MD5Update(ctx, pad, sizeof(pad));
   _md5_u32le(ctx, (uint32_t)v1->top_margin);
   _md5_u32le(ctx, (uint32_t)v1->bottom_margin);
   _md5_u32le(ctx, (uint32_t)v1->left_margin);
   _md5_u32le(ctx, (uint32_t)v1->right_margin);
   _md5_u32le(ctx, (uint32_t)v1->had_cr_x);
   _md5_u32le(ctx, (uint32_t)v1->had_cr_y);
   flags = (uint32_t)(v1->lr_margins | (v1->restrict_cursor << 1) |
                      (v1->multibyte << 2) | (v1->alt_kp << 3) |
                      (v1->insert << 4) | (v1->appcursor << 5) |
                      (v1->wrap << 6) | (v1->crlf << 7) |
                      (v1->send_bs << 8) | (v1->kbd_lock << 9) |
                      (v1->reverse << 10) | (v1->no_autorepeat << 11) |
                      (v1->cjk_ambiguous_wide << 12) |
                      (v1->hide_cursor << 13) |
                      (v1->combining_strike << 14) |
                      (v1->sace_rectangular << 15) |
                      (v1->esc_keycode << 16) |
                      (v1->alternate_esc << 17));
   _md5_u32le(ctx, flags);
   for (i = 0; i < (int)(sizeof(v1->xmod) / sizeof(v1->xmod[0])); i++)
     _md5_u32le(ctx, (uint32_t)v1->xmod[i]);
}

/* Emit the frozen image of a cursor: cx, cy, then the wrapnext flag in the
 * low bit of its byte, followed by the three zero padding bytes the frozen
 * struct image carried. */
static void
_tytest_cursor_to_md5(MD5_CTX *ctx, const Term_Cursor *c)
{
   static const unsigned char pad[3] = {0, 0, 0};
   unsigned char wrapnext = c->wrapnext ? 1 : 0;

   _md5_u32le(ctx, (uint32_t)c->cx);
   _md5_u32le(ctx, (uint32_t)c->cy);
   MD5Update(ctx, &wrapnext, 1);
   MD5Update(ctx, pad, sizeof(pad));
}

/* Emit the frozen images of a run of cells, then the RGB colours those
 * images cannot hold, in cell order, tagged -- the same two-pass order the
 * raw struct images were hashed in. */
static void
_tytest_termcells_to_md5(MD5_CTX *ctx, const Termcell *cells, ssize_t count)
{
   ssize_t i;

   for (i = 0; i < count; i++)
     {
        tytest_termatt_v1 v1;

        _termatt_to_v1(&cells[i].att, &v1);
        _md5_u32le(ctx, (uint32_t)cells[i].codepoint);
        _tytest_termatt_to_md5(ctx, &v1);
     }
   for (i = 0; i < count; i++)
     {
        unsigned char extra[8];
        size_t extra_len = 0;

        _termatt_rgb_to_extra(&cells[i].att, extra, &extra_len);
        if (extra_len > 0)
          {
             MD5Update(ctx, extra, extra_len);
          }
     }
}

typedef struct tag_Termpty_Tests
{
   uint64_t backsize, backpos;
   Backlog_Beacon backlog_beacon;
   Term_State_V1 termstate;
   Term_Cursor cursor_state;
   Term_Cursor cursor_save[2];
   int w, h;
   uint64_t altbuf     : 1;
   uint64_t mouse_mode : 3;
   uint64_t mouse_ext  : 2;
   uint64_t bracketed_paste : 1;
} __attribute((__packed__)) Termpty_Tests;

static void
_termpty_to_termpty_tests(Termpty *ty, Termpty_Tests *tt)
{
   memset(tt, '\0', sizeof(*tt));
   /* what the ring is once a reader gets to it */
   termpty_backlog_follow(ty);
   /* the scrollback asked for: the ring is sized from the store's pages */
   tt->backsize = ty->backlog_scrollback;
   tt->backpos = ty->backpos;
   tt->backlog_beacon = ty->backlog_beacon;
   {
      /* Local copy: tt is a packed struct, so &tt->termstate is unaligned. */
      Term_State_V1 v1;

      _termstate_to_v1(&ty->termstate, &v1);
      memcpy(&tt->termstate, &v1, sizeof(v1));
   }
   tt->cursor_state = ty->cursor_state;
   tt->cursor_save[0] = ty->cursor_save[0];
   tt->cursor_save[1] = ty->cursor_save[1];
   tt->w = ty->w;
   tt->h = ty->h;
   tt->altbuf = ty->altbuf;
   tt->mouse_mode = ty->mouse_mode;
   tt->mouse_ext = ty->mouse_ext;
   tt->bracketed_paste = ty->bracketed_paste;
}

/* Fold the scrollback into the checksum.
 *
 * Only backsize/backpos/beacon used to be covered, so everything that had
 * scrolled off the screen was invisible to the tests -- which is precisely
 * where a bug in the scroll or text-append path shows up first. Rows are read
 * back through termpty_cellrow_get() rather than reached into directly, so the
 * test keeps comparing what a reader of the backlog would see even if how a
 * row is stored changes. */
static void
_checksum_backlog(Termpty *ty, MD5_CTX *ctx)
{
   ssize_t len = termpty_backlog_length(ty);
   int y;

   for (y = 1; y <= (int)len; y++)
     {
        const Termcell *cells;
        ssize_t w = 0;

        cells = termpty_cellrow_get(ty, -y, &w);
        if (!cells || (w < 0)) w = 0;
        /* Fixed width, not sizeof(ssize_t): the checksum is compared across
         * machines and must not depend on the size of a pointer. */
        _md5_u32le(ctx, (uint32_t)w);
        if (cells && (w > 0))
          _tytest_termcells_to_md5(ctx, cells, w);
     }
}

static void
_checksum_screen(MD5_CTX *ctx, const Termcell *cells, int w, int h)
{
   _tytest_termcells_to_md5(ctx, cells, (ssize_t)w * h);
}

static void
_tytest_checksum_hex(Termpty *ty, char *md5out)
{
   MD5_CTX ctx;
   Termpty_Tests tests;
   /* Local copies: Termpty_Tests is packed, so the addresses of its
    * sub-structs would be unaligned. */
   Term_State_V1 termstate;
   Term_Cursor cursor_state, cursor_save0, cursor_save1;
   unsigned char hash[MD5_HASHBYTES];
   static const char hex[] = "0123456789abcdef";
   int n;

   _termpty_to_termpty_tests(ty, &tests);
   termstate = tests.termstate;
   cursor_state = tests.cursor_state;
   cursor_save0 = tests.cursor_save[0];
   cursor_save1 = tests.cursor_save[1];

   MD5Init(&ctx);
   _md5_u64le(&ctx, tests.backsize);
   _md5_u64le(&ctx, tests.backpos);
   _md5_u32le(&ctx, (uint32_t)tests.backlog_beacon.screen_y);
   _md5_u32le(&ctx, (uint32_t)tests.backlog_beacon.backlog_y);
   _tytest_termstate_to_md5(&ctx, &termstate);
   _tytest_cursor_to_md5(&ctx, &cursor_state);
   _tytest_cursor_to_md5(&ctx, &cursor_save0);
   _tytest_cursor_to_md5(&ctx, &cursor_save1);
   _md5_u32le(&ctx, (uint32_t)tests.w);
   _md5_u32le(&ctx, (uint32_t)tests.h);
   /* altbuf, mouse_mode, mouse_ext and bracketed_paste packed LSB-first into
    * the 7 bits the packed struct's bit-field occupied, not into a full
    * 64-bit unit: GCC stores the 7 declared bits tightly in a packed
    * struct, and the raw struct image hashed only that one byte. */
   {
      unsigned char modes = (unsigned char)(tests.altbuf |
                                            (tests.mouse_mode << 1) |
                                            (tests.mouse_ext << 4) |
                                            (tests.bracketed_paste << 6));

      MD5Update(&ctx, &modes, sizeof(modes));
   }
   /* The SGR state may hold RGB colours, which the frozen image cannot
    * carry: append them, tagged, only when set. */
   {
      unsigned char extra[8];
      size_t extra_len = 0;

      _termatt_rgb_to_extra(&ty->termstate.att, extra, &extra_len);
      MD5Update(&ctx, (unsigned char const*)extra, extra_len);
   }
   /* The screens */
   _checksum_screen(&ctx, ty->screen, ty->w, ty->h);
   _checksum_screen(&ctx, ty->screen2, ty->w, ty->h);
   /* The scrollback */
   _checksum_backlog(ty, &ctx);
   /* Icon/Title */
   if (ty->prop.icon)
     {
        MD5Update(&ctx,
                  (unsigned char const*)ty->prop.icon,
                  strlen(ty->prop.icon));
     }
   else
     {
        MD5Update(&ctx, (unsigned char const*)"(NULL)", 6);
     }
   if (ty->prop.title)
     {
        MD5Update(&ctx,
                  (unsigned char const*)ty->prop.title,
                  strlen(ty->prop.title));
     }
   else
     {
        MD5Update(&ctx, (unsigned char const*)"(NULL)", 6);
     }
   /* Working directory. Hashed only when set, with no "(NULL)" sentinel, so
    * that the byte stream is unchanged for every test that never sends
    * OSC 7. An empty value is rejected at parse time, so "unset" and "set to
    * empty" cannot be confused. */
   if (ty->prop.cwd)
     {
        MD5Update(&ctx,
                  (unsigned char const*)ty->prop.cwd,
                  strlen(ty->prop.cwd));
     }
   /* Hashed only when there are some, so tests that send none are unchanged. */
   const char *notifications = tytest_notifications_get();
   if (notifications)
     {
        MD5Update(&ctx, (unsigned char const*)notifications,
                  strlen(notifications));
     }

   /* Progress (OSC 9;4). Hashed only when the indicator is shown, so the
    * byte stream is unchanged for every test that never reports one. */
   if (ty->progress.state != TERMPTY_PROGRESS_NONE)
     {
        MD5Update(&ctx, (unsigned char const*)&ty->progress.state, 1);
        MD5Update(&ctx, &ty->progress.value, 1);
     }

   /* Program status records (OSC 7501), least recently updated first,
    * so tests that send none are unchanged. */
   if (ty->program_records)
     {
        const Eina_Inlist *l;
        char line[TERMPTY_PROGRAM_STATUS_LINE_MAX];

        /* no EINA_INLIST_FOREACH: it trips the undefined-behavior sanitizer */
        for (l = ty->program_records; l; l = l->next)
          {
             const Termpty_Program_Record *rec =
                EINA_INLIST_CONTAINER_GET(l, Termpty_Program_Record);

             snprintf(line, sizeof(line), "%s|%d|%d|%d|%s|%s|%s\n",
                      rec->id, (int)rec->state, (int)rec->kind,
                      (int)rec->progress, rec->app,
                      rec->title ? rec->title : "-",
                      rec->msg ? rec->msg : "-");
             MD5Update(&ctx, (unsigned char const*)line, strlen(line));
          }
     }

   /* Cursor shape */
   const char *cursor_shape = tytest_cursor_shape_get();
   MD5Update(&ctx, (unsigned char const*)cursor_shape,
             strlen(cursor_shape));
   /* Write buffer */
   if (ty->write_buffer.len)
     {
        MD5Update(&ctx, (unsigned char const*)ty->write_buffer.buf,
                  ty->write_buffer.len);
     }

   MD5Final(hash, &ctx);

   for (n = 0; n < MD5_HASHBYTES; n++)
     {
        md5out[2 * n] = hex[hash[n] >> 4];
        md5out[2 * n + 1] = hex[hash[n] & 0x0f];
     }
   md5out[2 * MD5_HASHBYTES] = '\0';
}

static void
_tytest_checksum(Termpty *ty)
{
   char md5out[(2 * MD5_HASHBYTES) + 1];

   _tytest_checksum_hex(ty, md5out);
   printf("%s", md5out);
}

/* The fuzzers' test case format: a 3-byte header then the body. Feed the
 * header'd cases and check what reaches the parser: the expansion decides
 * what a fuzzer input turns into, so a wrong expansion would silently fuzz
 * something else than the test case says. */
int
tytest_fuzz_header(void)
{
   static const char body[] = "ABCDEFGHIJKLMNOP";
   unsigned char data[TY_FUZZ_HEADER_SIZE + sizeof(body) - 1];
   const char *stream;
   int len;

   /* feed_input() feeds, and feeding needs the shared Termpty */
   tytest_common_init();

   memcpy(data + TY_FUZZ_HEADER_SIZE, body, sizeof(body) - 1);

   /* The seeds' default header, 0x07 0x00 0x00: 4096-byte reads, no
    * repeat. The stream is the body as it stands. */
   data[0] = 0x07;
   data[1] = 0x00;
   data[2] = 0x00;
   tytest_common_feed_input(data, sizeof(data));
   stream = tytest_common_stream_get(&len);
   assert(len == (int)sizeof(body) - 1);
   assert(stream && memcmp(stream, body, sizeof(body) - 1) == 0);

   /* Byte 2 selects where the repeated span starts: 255 puts it on the
    * last byte, and byte 1 = 2 feeds that byte 2^2 = 4 times. */
   data[0] = 0x07;
   data[1] = 0x02;
   data[2] = 0xff;
   tytest_common_feed_input(data, sizeof(data));
   stream = tytest_common_stream_get(&len);
   assert(len == 19);
   assert(stream && memcmp(stream, "ABCDEFGHIJKLMNO" "PPPP", 19) == 0);

   /* Byte 1 is an exponent: 2^20 additions of the 16-byte span overflow
    * the 1 MiB stream cap, so the stream is truncated at exactly that. */
   data[0] = 0x07;
   data[1] = 20;
   data[2] = 0x00;
   tytest_common_feed_input(data, sizeof(data));
   stream = tytest_common_stream_get(&len);
   assert(len == TY_FUZZ_STREAM_MAX);
   assert(stream && memcmp(stream, body, sizeof(body) - 1) == 0);

   tytest_common_shutdown();
   return 0;
}

/* A fuzzer input gets TY_FUZZ_RESIZE_MAX resizes: feed one more, each to
 * a new width, and check the last one is ignored. */
int
tytest_fuzz_resize_max(void)
{
   unsigned char data[TY_FUZZ_HEADER_SIZE + (TY_FUZZ_RESIZE_MAX + 1) * 16];
   int len = TY_FUZZ_HEADER_SIZE, i;
   Termpty *ty;

   tytest_common_init();
   ty = tytest_termpty_get();

   data[0] = 0x07;
   data[1] = 0x00;
   data[2] = 0x00;
   for (i = 0; i <= TY_FUZZ_RESIZE_MAX; i++)
     len += snprintf((char *)data + len, sizeof(data) - len,
                     "\x1b[8;24;%dt", TY_W + 1 + i);
   tytest_common_feed_input(data, len);
   assert(ty->w == TY_W + TY_FUZZ_RESIZE_MAX);

   /* the budget is per input */
   tytest_common_reset();
   tytest_common_feed_input(data, len);
   assert(ty->w == TY_W + TY_FUZZ_RESIZE_MAX);

   tytest_common_shutdown();
   return 0;
}

/* A reset state is a fresh state: feed sequences that allocate (title,
 * title stack, hyperlink, synchronized-update snapshot, OSC 52, backlog
 * rows), reset, and check the checksum equals the one right after a fresh
 * tytest_common_init(). A parse-only reset returning a different state
 * would make fuzzer crashes depend on previous inputs. */
int
tytest_reset(void)
{
   static const char data[] =
      "\x1b]0;hello\x07"                       /* sets the title */
      "\x1b[22t"                               /* pushes it */
      "\x1b]8;;https://example.org\x1b\\link"  /* allocates a hyperlink */
      "\x1b]8;;\x1b\\"
      "\x1b[?2026h\x1b[?2026l"                 /* synchronized update */
      "\x1b]52;c;aGVsbG8=\x07"                 /* OSC 52 accumulation */
      "\x1b[2Khello world\r\n的所有人类\r\n";   /* scrolls the backlog */
   Termpty *ty;
   char fresh[(2 * MD5_HASHBYTES) + 1];
   char after[(2 * MD5_HASHBYTES) + 1];
   int len = sizeof(data) - 1;
   int i;

   /* The synchronized-update watchdog runs on an ecore timer; the sync
    * unit tests ecore_init() for the same reason. */
   ecore_init();
   tytest_common_init();
   ty = tytest_termpty_get();
   _tytest_checksum_hex(ty, fresh);

   for (i = 0; i < len; i += 3)
     tytest_common_feed(data + i, MIN(3, len - i));

   tytest_common_reset();

   _tytest_checksum_hex(ty, after);
   assert(strcmp(fresh, after) == 0);

   tytest_common_shutdown();
   ecore_shutdown();
   return 0;
}


/* Render a cell's codepoint into a dump-safe form.
 *
 * Anything that would move the cursor or otherwise talk back to the terminal
 * displaying the dump has to be escaped, or reading a dump would garble the
 * reader's own screen. */
static void
_dump_codepoint(Eina_Unicode g)
{
   char utf8[8];
   int n;

   if (g == 0)
     {
        putchar(' ');
        return;
     }
   /* Media blocks are encoded with bit 31 set and are not text at all. */
   if (g & 0x80000000)
     {
        printf("\\B");
        return;
     }
   if (g < 0x20 || g == 0x7f)
     {
        printf("\\x%02x", (unsigned int)g);
        return;
     }
   n = codepoint_to_utf8(g, utf8);
   if (n <= 0)
     {
        printf("\\u%04x", (unsigned int)g);
        return;
     }
   fwrite(utf8, 1, n, stdout);
}

/* Emit one row as text plus a run-length summary of its attributes.
 *
 * Attributes are summarised rather than printed per cell because the point is
 * to make a diff between two dumps land on the cell that actually differs,
 * without burying it in eighty identical attribute records. */
static void
_dump_row(const Termcell *cells, int w, const char *label)
{
   int x, start;

   printf("%s |", label);
   for (x = 0; x < w; x++)
     _dump_codepoint(cells[x].codepoint);
   printf("|\n");

   x = 0;
   while (x < w)
     {
        const Termatt *a = &cells[x].att;

        start = x;
        while ((x < w) &&
               (memcmp(&cells[x].att, a, sizeof(Termatt)) == 0))
          x++;
        /* Skip the default run: saying nothing is clearer than saying nothing
         * verbosely, and it keeps a clean screen's dump short. */
        if ((a->fg != 0) || (a->bg != 0) || a->bold || a->faint || a->italic ||
            a->underline || a->blink || a->blink2 || a->inverse ||
            a->invisible || a->strike || a->fg256 || a->bg256 ||
            a->fgintense || a->bgintense || a->dblwidth || a->autowrapped ||
            a->newline || a->fraktur || a->framed || a->encircled ||
            a->overlined || a->link_id || a->fgrgb || a->bgrgb)
          {
             printf("%s  att %d-%d fg=%u bg=%u", label, start, x - 1,
                    (unsigned)a->fg, (unsigned)a->bg);
             if (a->fgrgb)      printf(" fgrgb=#%06x", (unsigned)a->fg);
             if (a->bgrgb)      printf(" bgrgb=#%06x", (unsigned)a->bg);
             if (a->fg256)      printf(" fg256");
             if (a->bg256)      printf(" bg256");
             if (a->fgintense)  printf(" fgint");
             if (a->bgintense)  printf(" bgint");
             if (a->bold)       printf(" bold");
             if (a->faint)      printf(" faint");
             if (a->italic)     printf(" italic");
             if (a->underline)  printf(" underline");
             if (a->blink)      printf(" blink");
             if (a->blink2)     printf(" blink2");
             if (a->inverse)    printf(" inverse");
             if (a->invisible)  printf(" invisible");
             if (a->strike)     printf(" strike");
             if (a->dblwidth)   printf(" dblwidth");
             if (a->autowrapped) printf(" autowrapped");
             if (a->newline)    printf(" newline");
             if (a->fraktur)    printf(" fraktur");
             if (a->framed)     printf(" framed");
             if (a->encircled)  printf(" encircled");
             if (a->overlined)  printf(" overlined");
             if (a->link_id)    printf(" link=%u", (unsigned)a->link_id);
             printf("\n");
          }
     }
}

/* Human-readable counterpart to _tytest_checksum().
 *
 * The checksum answers "did anything change"; this answers "what changed",
 * which is the question a scalar-versus-SIMD parity failure actually raises.
 * Two dumps piped through diff point straight at the offending cell. */
static void
_tytest_dump(Termpty *ty)
{
   ssize_t backlog_len;
   int y;

   printf("geom w=%d h=%d\n", ty->w, ty->h);
   printf("cursor x=%d y=%d wrapnext=%d shape=%s\n",
          ty->cursor_state.cx, ty->cursor_state.cy,
          (int)ty->cursor_state.wrapnext, tytest_cursor_shape_get());
   printf("mode altbuf=%d insert=%d wrap=%d bracketed_paste=%d\n",
          (int)ty->altbuf, (int)ty->termstate.insert,
          (int)ty->termstate.wrap, (int)ty->bracketed_paste);
   printf("margin top=%d bottom=%d left=%d right=%d restrict=%d\n",
          ty->termstate.top_margin, ty->termstate.bottom_margin,
          ty->termstate.left_margin, ty->termstate.right_margin,
          (int)ty->termstate.restrict_cursor);
   printf("title=%s\n", ty->prop.title ? ty->prop.title : "(NULL)");
   printf("icon=%s\n", ty->prop.icon ? ty->prop.icon : "(NULL)");
   printf("cwd=%s\n", ty->prop.cwd ? ty->prop.cwd : "(NULL)");
   printf("pointer=%s\n", ty->prop.pointer ? ty->prop.pointer : "(NULL)");
   printf("progress state=%d value=%d\n",
          (int)ty->progress.state, (int)ty->progress.value);
   printf("decoding_errors=%u\n", ty->decoding_errors);
   if (ty->program_records)
     {
        const Eina_Inlist *l;

        for (l = ty->program_records; l; l = l->next)
          {
             const Termpty_Program_Record *rec =
                EINA_INLIST_CONTAINER_GET(l, Termpty_Program_Record);

             printf("program_status id=%s state=%d kind=%d progress=%d "
                    "app=%s title=%s msg=%s\n",
                    rec->id, (int)rec->state, (int)rec->kind,
                    (int)rec->progress, rec->app,
                    rec->title ? rec->title : "(none)",
                    rec->msg ? rec->msg : "(none)");
          }
     }
   printf("notifications=%s\n",
          tytest_notifications_get() ? tytest_notifications_get() : "(none)");

   backlog_len = termpty_backlog_length(ty);
   printf("backlog rows=%d\n", (int)backlog_len);
   for (y = (int)backlog_len; y >= 1; y--)
     {
        const Termcell *cells;
        ssize_t w = 0;
        char label[32];

        cells = termpty_cellrow_get(ty, -y, &w);
        snprintf(label, sizeof(label), "b%-4d", -y);
        if (cells && (w > 0)) _dump_row(cells, (int)w, label);
        else printf("%s ||\n", label);
     }

   printf("screen\n");
   for (y = 0; y < ty->h; y++)
     {
        char label[32];

        snprintf(label, sizeof(label), "s%-4d", y);
        _dump_row(&(TERMPTY_SCREEN(ty, 0, y)), ty->w, label);
     }

   if (ty->write_buffer.len)
     {
        size_t i;

        printf("reply ");
        for (i = 0; i < ty->write_buffer.len; i++)
          {
             unsigned char ch = (unsigned char)ty->write_buffer.buf[i];

             if ((ch >= 0x20) && (ch < 0x7f)) putchar(ch);
             else printf("\\x%02x", ch);
          }
        printf("\n");
     }
}

static void
_usage(const char *argv0)
{
   fprintf(stderr,
           "usage: %s                 read escape codes on stdin, print a state checksum\n"
           "       %s --dump          same, but print the state in a diffable text form\n"
           "       %s <test>|all      run the built-in unit tests\n",
           argv0, argv0, argv0);
}

int
main(int argc, char **argv)
{
   Eina_Bool dump = EINA_FALSE;
   int chunk = 0;
   int i, ret = 0;

   /* Before the argument loop: the unit-test path returns out of it without
    * ever reaching tytest_common_init(), and several of those tests drive the
    * real parser. Leaving the kernels un-dispatched there would make
    * TERMINOLOGY_SIMD_DISABLE silently ineffective for 'tytest all'. Eina
    * comes first so that simd_init() sees the CPU features. */
   eina_init();
   simd_init();
   emile_init();
   _log_domain = eina_log_domain_register("tytest", NULL);

   for (i = 1; i < argc; i++)
     {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help"))
          {
             _usage(argv[0]);
             goto done;
          }
        else if (!strcmp(argv[i], "--dump")) dump = EINA_TRUE;
        else if (!strncmp(argv[i], "--chunk=", 8)) chunk = atoi(argv[i] + 8);
        /* Anything else is a unit test name, and those take over entirely. */
        else
          {
             ret = _run_tytests(argc, argv);
             /* Unit tests may run ecore_shutdown(), which queues the eo
              * class and vtable frees on eina's main freeq. A running main
              * loop drains that queue; there is none on this path, so the
              * queued memory would be reported as leaked. */
             eina_freeq_clear(eina_freeq_main_get());
             goto done;
          }
     }

   ecore_init();

   tytest_common_init();
   if (chunk > 0) tytest_common_set_chunk(chunk);

   tytest_common_main_loop();

   if (dump) _tytest_dump(tytest_termpty_get());
   else _tytest_checksum(tytest_termpty_get());

   tytest_common_shutdown();

   ecore_shutdown();
done:
   emile_shutdown();
   eina_shutdown();

   return ret;
}
