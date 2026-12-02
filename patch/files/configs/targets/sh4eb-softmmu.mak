TARGET_ARCH=sh4
TARGET_BIG_ENDIAN=y
# hobicom: SMP (-smp N) を vCPU ごとのホストスレッドで回す (CAS.L / TAS.B はアトミック命令で生成)
TARGET_SUPPORTS_MTTCG=y
