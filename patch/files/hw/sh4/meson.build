sh4_ss = ss.source_set()
sh4_ss.add(when: 'CONFIG_SH7750', if_true: files(
  'sh7750.c',
  'sh7750_regnames.c',
))
sh4_ss.add(when: 'CONFIG_R2D', if_true: files('r2d.c'))
sh4_ss.add(when: 'CONFIG_HOBICOM', if_true: files('hobicom.c', 'hobicom_w5500.c', 'emu2413.c', 'emu76489.c'))
sh4_ss.add(when: ['CONFIG_HOBICOM', 'CONFIG_SDL'], if_true: [sdl])

hw_arch += {'sh4': sh4_ss}
