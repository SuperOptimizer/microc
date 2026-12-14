/* the tools, by name */
int cat_main(int argc, char **argv);
int rm_main(int argc, char **argv);
int mkdir_main(int argc, char **argv);
int rmdir_main(int argc, char **argv);
int mv_main(int argc, char **argv);
int cp_main(int argc, char **argv);
int ln_main(int argc, char **argv);
int install_main(int argc, char **argv);
int touch_main(int argc, char **argv);
int chmod_main(int argc, char **argv);
int ls_main(int argc, char **argv);
int readlink_main(int argc, char **argv);
int mktemp_main(int argc, char **argv);
int cmp_main(int argc, char **argv);
int tee_main(int argc, char **argv);
int dd_main(int argc, char **argv);
int stat_main(int argc, char **argv);
int truncate_main(int argc, char **argv);
int true_main(int argc, char **argv);
int false_main(int argc, char **argv);
int pwd_main(int argc, char **argv);
int head_main(int argc, char **argv);
int tail_main(int argc, char **argv);
int wc_main(int argc, char **argv);
int basename_main(int argc, char **argv);
int dirname_main(int argc, char **argv);
int sleep_main(int argc, char **argv);
int env_main(int argc, char **argv);
int uname_main(int argc, char **argv);
int hostname_main(int argc, char **argv);
int whoami_main(int argc, char **argv);
int id_main(int argc, char **argv);
int groups_main(int argc, char **argv);
int nproc_main(int argc, char **argv);
int getconf_main(int argc, char **argv);
int seq_main(int argc, char **argv);
int which_main(int argc, char **argv);
int date_main(int argc, char **argv);
int expr_main(int argc, char **argv);
int tr_main(int argc, char **argv);
int cut_main(int argc, char **argv);
int sort_main(int argc, char **argv);
int uniq_main(int argc, char **argv);
int vi_main(int argc, char **argv);
int less_main(int argc, char **argv);
int stty_main(int argc, char **argv);
int clear_main(int argc, char **argv);
int reset_main(int argc, char **argv);
int tput_main(int argc, char **argv);
int tty_main(int argc, char **argv);
int chown_main(int argc, char **argv);
int mkfifo_main(int argc, char **argv);
int sync_main(int argc, char **argv);
int time_main(int argc, char **argv);
int watch_main(int argc, char **argv);
int tree_main(int argc, char **argv);
int hexdump_main(int argc, char **argv);
int xxd_main(int argc, char **argv);
int strings_main(int argc, char **argv);
int file_main(int argc, char **argv);
int base64_main(int argc, char **argv);
int cksum_main(int argc, char **argv);
int printenv_main(int argc, char **argv);
int yes_main(int argc, char **argv);
int tac_main(int argc, char **argv);
int nl_main(int argc, char **argv);
int paste_main(int argc, char **argv);
int split_main(int argc, char **argv);
int column_main(int argc, char **argv);
int wget_main(int argc, char **argv);
int rsync_main(int argc, char **argv);
int sums_main(int argc, char **argv);
int ip_main(int argc, char **argv);
int ifconfig_main(int argc, char **argv);
int ping_main(int argc, char **argv);
int nc_main(int argc, char **argv);
int dmesg_main(int argc, char **argv);
int mount_main(int argc, char **argv);
int getent_main(int argc, char **argv);
int top_main(int argc, char **argv);
int uptime_main(int argc, char **argv);
int lscpu_main(int argc, char **argv);
int pidof_main(int argc, char **argv);
int kill_main(int argc, char **argv);
int free_main(int argc, char **argv);
int comm_main(int argc, char **argv);
int od_main(int argc, char **argv);
int xargs_main(int argc, char **argv);
int sha1sum_main(int argc, char **argv);
int sha256sum_main(int argc, char **argv);
int grep_main(int argc, char **argv);
int diff_main(int argc, char **argv);
int readelf_main(int argc, char **argv);
int ldd_main(int argc, char **argv);
int bc_main(int argc, char **argv);
int sed_main(int argc, char **argv);
int find_main(int argc, char **argv);
int awk_main(int argc, char **argv);
int gzip_main(int argc, char **argv);
int bzip2_main(int argc, char **argv);
int tar_main(int argc, char **argv);
int zstd_main(int argc, char **argv);
int xz_main(int argc, char **argv);
int zip_main(int argc, char **argv);
int unzip_main(int argc, char **argv);
int msync_main(int argc, char **argv);
int scp_main(int argc, char **argv);
int patch_main(int argc, char **argv);
int init_main(int argc, char **argv);
int timeout_main(int argc, char **argv);
int flock_main(int argc, char **argv);
int nice_main(int argc, char **argv);
int du_main(int argc, char **argv);
int df_main(int argc, char **argv);
int ps_main(int argc, char **argv);
int pgrep_main(int argc, char **argv);
int md5sum_main(int argc, char **argv);
int setsid_main(int argc, char **argv);
int nohup_main(int argc, char **argv);
int lslocks_main(int argc, char **argv);

static const struct {
    const char *name;
    applet_fn fn;
} applets[] = {
    { "sh", sh_main },
    { "echo", echo_main },
    { "printf", printf_main },
    { "test", test_main },
    { "[", test_main },
    { "cat", cat_main },
    { "rm", rm_main },
    { "mkdir", mkdir_main },
    { "rmdir", rmdir_main },
    { "mv", mv_main },
    { "cp", cp_main },
    { "ln", ln_main },
    { "install", install_main },
    { "touch", touch_main },
    { "chmod", chmod_main },
    { "ls", ls_main },
    { "readlink", readlink_main },
    { "realpath", readlink_main },
    { "mktemp", mktemp_main },
    { "cmp", cmp_main },
    { "tee", tee_main },
    { "dd", dd_main },
    { "stat", stat_main },
    { "truncate", truncate_main },
    { "true", true_main },
    { "false", false_main },
    { "pwd", pwd_main },
    { "head", head_main },
    { "tail", tail_main },
    { "wc", wc_main },
    { "basename", basename_main },
    { "dirname", dirname_main },
    { "sleep", sleep_main },
    { "env", env_main },
    { "uname", uname_main },
    { "hostname", hostname_main },
    { "whoami", whoami_main },
    { "id", id_main },
    { "groups", groups_main },
    { "nproc", nproc_main },
    { "getconf", getconf_main },
    { "seq", seq_main },
    { "which", which_main },
    { "date", date_main },
    { "expr", expr_main },
    { "tr", tr_main },
    { "cut", cut_main },
    { "sort", sort_main },
    { "uniq", uniq_main },
    { "vi", vi_main },
    { "less", less_main },
    { "more", less_main },
    { "stty", stty_main },
    { "clear", clear_main },
    { "reset", reset_main },
    { "tput", tput_main },
    { "tty", tty_main },
    { "chown", chown_main },
    { "chgrp", chown_main },
    { "mkfifo", mkfifo_main },
    { "sync", sync_main },
    { "time", time_main },
    { "watch", watch_main },
    { "tree", tree_main },
    { "hexdump", hexdump_main },
    { "hd", hexdump_main },
    { "xxd", xxd_main },
    { "strings", strings_main },
    { "file", file_main },
    { "base64", base64_main },
    { "cksum", cksum_main },
    { "printenv", printenv_main },
    { "yes", yes_main },
    { "tac", tac_main },
    { "nl", nl_main },
    { "paste", paste_main },
    { "split", split_main },
    { "column", column_main },
    { "wget", wget_main },
    { "rsync", rsync_main },
    { "sha224sum", sums_main },
    { "sha384sum", sums_main },
    { "sha512sum", sums_main },
    { "ip", ip_main },
    { "ifconfig", ifconfig_main },
    { "ping", ping_main },
    { "nc", nc_main },
    { "dmesg", dmesg_main },
    { "mount", mount_main },
    { "umount", mount_main },
    { "getent", getent_main },
    { "top", top_main },
    { "uptime", uptime_main },
    { "lscpu", lscpu_main },
    { "pidof", pidof_main },
    { "killall", pidof_main },
    { "view", vi_main },
    { "kill", kill_main },
    { "free", free_main },
    { "comm", comm_main },
    { "od", od_main },
    { "xargs", xargs_main },
    { "sha1sum", sums_main },
    { "sha256sum", sums_main },
    { "grep", grep_main },
    { "egrep", grep_main },
    { "fgrep", grep_main },
    { "diff", diff_main },
    { "readelf", readelf_main },
    { "ldd", ldd_main },
    { "bc", bc_main },
    { "sed", sed_main },
    { "find", find_main },
    { "awk", awk_main },
    { "gzip", gzip_main },
    { "bzip2", bzip2_main },
    { "gunzip", gzip_main },
    { "zcat", gzip_main },
    { "bunzip2", bzip2_main },
    { "bzcat", bzip2_main },
    { "zstd", zstd_main },
    { "unzstd", zstd_main },
    { "zstdcat", zstd_main },
    { "xz", xz_main },
    { "unxz", xz_main },
    { "xzcat", xz_main },
    { "zip", zip_main },
    { "unzip", unzip_main },
    { "msync", msync_main },
    { "scp", scp_main },
    { "patch", patch_main },
    { "tar", tar_main },
    { "init", init_main },
    { "timeout", timeout_main },
    { "flock", flock_main },
    { "nice", nice_main },
    { "du", du_main },
    { "df", df_main },
    { "ps", ps_main },
    { "pgrep", pgrep_main },
    { "pkill", pgrep_main },
    { "md5sum", sums_main },
    { "setsid", setsid_main },
    { "nohup", nohup_main },
    { "lslocks", lslocks_main },
    { 0, 0 }
};
