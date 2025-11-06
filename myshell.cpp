#include <bits/stdc++.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/signalfd.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <termios.h>
#include <errno.h>

using namespace std;

// ---------- Data structures for jobs ----------
enum JobStatus { RUNNING, STOPPED, DONE };

struct Job {
    int job_id;
    pid_t pgid;
    string command_line;
    JobStatus status;
};

static vector<Job> jobs;
static int next_job_id = 1;

// Terminal settings and shell PGID
static pid_t shell_pgid;
static struct termios shell_tmodes;
static int shell_terminal;

// ---------- Utility ----------
static void safe_perror(const string &s) {
    perror(s.c_str());
}

// Trim helpers
static inline string trim(const string &s) {
    size_t a = s.find_first_not_of(" \t\n\r");
    if (a == string::npos) return "";
    size_t b = s.find_last_not_of(" \t\n\r");
    return s.substr(a, b - a + 1);
}

// ---------- Job control helpers ----------
static Job* find_job_by_pgid(pid_t pgid) {
    for (auto &j : jobs) if (j.pgid == pgid) return &j;
    return nullptr;
}

static Job* find_job_by_id(int jid) {
    for (auto &j : jobs) if (j.job_id == jid) return &j;
    return nullptr;
}

static void remove_done_jobs() {
    jobs.erase(remove_if(jobs.begin(), jobs.end(), [](const Job &j){ return j.status == DONE; }), jobs.end());
}

static void print_jobs() {
    remove_done_jobs();
    for (auto &j : jobs) {
        const char *stat = (j.status == RUNNING ? "Running" : (j.status == STOPPED ? "Stopped" : "Done"));
        cout << "[" << j.job_id << "] " << stat << "    " << j.command_line << "\n";
    }
}

static void mark_job_status(pid_t pgid, JobStatus status) {
    Job* j = find_job_by_pgid(pgid);
    if (j) j->status = status;
}

// ---------- Signal handlers ----------
static void sigchld_handler(int signum) {
    (void)signum;
    // Reap children, update job statuses
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WUNTRACED | WNOHANG)) > 0) {
        // find which job this pid belongs to (via pgid)
        pid_t pgid = getpgid(pid);
        Job* j = find_job_by_pgid(pgid);
        if (!j) continue;
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            // Check if other processes remain in pg
            // If no processes, mark DONE
            // Simplify: mark done if waitpid indicated termination for process and no more children in pg
            j->status = DONE;
        } else if (WIFSTOPPED(status)) {
            j->status = STOPPED;
        } else if (WIFCONTINUED(status)) {
            j->status = RUNNING;
        }
    }
}

static void sigint_handler(int signum) {
    (void)signum;
    // Forward SIGINT to foreground process group
    pid_t fg = tcgetpgrp(shell_terminal);
    if (fg != shell_pgid) {
        kill(-fg, SIGINT);
    }
}

static void sigtstp_handler(int signum) {
    (void)signum;
    pid_t fg = tcgetpgrp(shell_terminal);
    if (fg != shell_pgid) {
        kill(-fg, SIGTSTP);
    }
}

// ---------- Parsing ----------
// We'll parse a command line into a sequence of "segments" separated by pipes.
// Each segment has argv vector and possible redirections and background flag is global for whole line.

struct CmdSegment {
    vector<string> argv;
    string infile;   // empty if none
    string outfile;  // empty if none
    bool append = false;
};

struct ParsedLine {
    vector<CmdSegment> segments;
    bool background = false;
};

static vector<string> tokenize_preserving_quotes(const string &line) {
    vector<string> out;
    string cur;
    bool in_single = false, in_double = false;
    for (size_t i=0;i<line.size();++i) {
        char c = line[i];
        if (c == '\'' && !in_double) { in_single = !in_single; continue; }
        if (c == '"' && !in_single) { in_double = !in_double; continue; }
        if (!in_single && !in_double && isspace((unsigned char)c)) {
            if (!cur.empty()) { out.push_back(cur); cur.clear(); }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static ParsedLine parse_line(const string &line_raw) {
    string line = trim(line_raw);
    ParsedLine pl;
    if (line.empty()) return pl;

    // detect background: trailing &
    if (!line.empty() && line.back() == '&') {
        pl.background = true;
        // remove last & (and possible spaces before)
        size_t pos = line.find_last_not_of(" \t\r\n");
        if (pos != string::npos) {
            if (line[pos] == '&') {
                line = trim(line.substr(0, pos));
            }
        }
    }

    // Split by pipes but keeping quoted tokens intact
    // We'll tokenize then reconstruct segments
    vector<string> tokens = tokenize_preserving_quotes(line);

    CmdSegment curseg;
    for (size_t i=0;i<tokens.size();++i) {
        string t = tokens[i];
        if (t == "|") {
            // push current segment
            if (!curseg.argv.empty()) {
                pl.segments.push_back(curseg);
                curseg = CmdSegment();
            }
            continue;
        } else if (t == "<") {
            if (i+1 < tokens.size()) {
                curseg.infile = tokens[++i];
            }
            continue;
        } else if (t == ">") {
            if (i+1 < tokens.size()) {
                curseg.outfile = tokens[++i];
                curseg.append = false;
            }
            continue;
        } else if (t == ">>") {
            if (i+1 < tokens.size()) {
                curseg.outfile = tokens[++i];
                curseg.append = true;
            }
            continue;
        } else {
            curseg.argv.push_back(t);
        }
    }
    if (!curseg.argv.empty() || !curseg.infile.empty() || !curseg.outfile.empty()) {
        pl.segments.push_back(curseg);
    }
    return pl;
}

// ---------- Builtins ----------
static bool is_number(const string &s) {
    for (char c : s) if (!isdigit((unsigned char)c) && c != '-') return false;
    return !s.empty();
}

static bool handle_builtin(const ParsedLine &pl) {
    if (pl.segments.empty() || pl.segments[0].argv.empty()) return true; // nothing
    const auto &argv = pl.segments[0].argv;
    const string &cmd = argv[0];

    if (cmd == "cd") {
        const char *path = nullptr;
        if (argv.size() >= 2) path = argv[1].c_str();
        else path = getenv("HOME");
        if (chdir(path) != 0) {
            safe_perror("cd");
        }
        return true;
    } else if (cmd == "exit") {
        cout << "Exiting myshell...\n";
        exit(0);
    } else if (cmd == "help") {
        cout << "myshell builtins:\n"
             << "  cd [dir]       change directory\n"
             << "  exit           exit shell\n"
             << "  jobs           list background and stopped jobs\n"
             << "  fg %job        bring job to foreground\n"
             << "  bg %job        continue job in background\n"
             << "  help           this message\n";
        return true;
    } else if (cmd == "jobs") {
        print_jobs();
        return true;
    } else if (cmd == "fg") {
        if (argv.size() < 2) {
            cout << "fg: job id required\n";
            return true;
        }
        string idstr = argv[1];
        if (idstr.size() && idstr[0] == '%') idstr = idstr.substr(1);
        if (!is_number(idstr)) { cout<<"fg: invalid job\n"; return true; }
        int jid = stoi(idstr);
        Job* j = find_job_by_id(jid);
        if (!j) { cout << "fg: no such job\n"; return true; }
        // Move job to foreground
        tcsetpgrp(shell_terminal, j->pgid);
        if (kill(-j->pgid, SIGCONT) < 0) safe_perror("kill(SIGCONT)");
        // Wait for job
        j->status = RUNNING;
        int status;
        waitpid(-j->pgid, &status, WUNTRACED);
        // restore shell to foreground
        tcsetpgrp(shell_terminal, shell_pgid);
        return true;
    } else if (cmd == "bg") {
        if (argv.size() < 2) {
            cout << "bg: job id required\n";
            return true;
        }
        string idstr = argv[1];
        if (idstr.size() && idstr[0] == '%') idstr = idstr.substr(1);
        if (!is_number(idstr)) { cout<<"bg: invalid job\n"; return true; }
        int jid = stoi(idstr);
        Job* j = find_job_by_id(jid);
        if (!j) { cout << "bg: no such job\n"; return true; }
        if (kill(-j->pgid, SIGCONT) < 0) safe_perror("kill(SIGCONT)");
        j->status = RUNNING;
        return true;
    }
    return false;
}

// ---------- Execution ----------
static char** vec_to_cstr_array(const vector<string> &v) {
    char **arr = (char **)calloc(v.size() + 1, sizeof(char*));
    for (size_t i=0;i<v.size();++i) arr[i] = strdup(v[i].c_str());
    arr[v.size()] = nullptr;
    return arr;
}

static void free_cstr_array(char **arr) {
    if (!arr) return;
    for (char **p = arr; *p; ++p) free(*p);
    free(arr);
}

// Launch a single segment process (used by pipeline launcher)
static pid_t launch_process(const CmdSegment &seg, int in_fd, int out_fd, pid_t pgid, bool set_pgid) {
    pid_t pid = fork();
    if (pid < 0) {
        safe_perror("fork");
        return -1;
    }
    if (pid == 0) {
        // Child
        // Set process group
        if (set_pgid) {
            if (pgid == 0) pgid = getpid();
            setpgid(0, pgid);
        }
        // If child should be in foreground, let the caller set terminal to pgid
        // Setup redirection
        if (in_fd != STDIN_FILENO) {
            dup2(in_fd, STDIN_FILENO);
            close(in_fd);
        }
        if (out_fd != STDOUT_FILENO) {
            dup2(out_fd, STDOUT_FILENO);
            close(out_fd);
        }
        // input redirection
        if (!seg.infile.empty()) {
            int fd = open(seg.infile.c_str(), O_RDONLY);
            if (fd < 0) { safe_perror("open infile"); exit(1); }
            dup2(fd, STDIN_FILENO);
            close(fd);
        }
        // output redirection
        if (!seg.outfile.empty()) {
            int flags = O_WRONLY | O_CREAT | (seg.append ? O_APPEND : O_TRUNC);
            int fd = open(seg.outfile.c_str(), flags, 0644);
            if (fd < 0) { safe_perror("open outfile"); exit(1); }
            dup2(fd, STDOUT_FILENO);
            close(fd);
        }
        // Convert argv
        char **argv = vec_to_cstr_array(seg.argv);
        // Restore default signals in child
        signal(SIGINT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        execvp(argv[0], argv);
        // If exec fails:
        cerr << "myshell: command not found: " << seg.argv[0] << "\n";
        free_cstr_array(argv);
        exit(127);
    } else {
        // Parent
        if (set_pgid) {
            if (pgid == 0) pgid = pid;
            setpgid(pid, pgid);
        } else {
            // still set child's pgid to its own pid for consistency
            setpgid(pid, pid);
        }
        return pid;
    }
}

// Execute the parsed line (possibly pipeline)
static void execute_parsed_line(const ParsedLine &pl, const string &line_str) {
    if (pl.segments.empty()) return;
    // check if builtin and single segment and no redirection/pipes/background
    bool is_single = (pl.segments.size() == 1);
    bool simple_builtin_eligible = is_single && !pl.background &&
        pl.segments[0].infile.empty() && pl.segments[0].outfile.empty();
    if (simple_builtin_eligible) {
        if (handle_builtin(pl)) return;
    }

    // For pipelines: set up fds
    int n = (int)pl.segments.size();
    vector<int> pipes_fd; // store fds to close later
    vector<pid_t> pids;
    pid_t pgid = 0;

    int in_fd = STDIN_FILENO;
    for (int i=0;i<n;++i) {
        int fdpipe[2] = {-1,-1};
        if (i < n-1) {
            if (pipe(fdpipe) < 0) { safe_perror("pipe"); return; }
        }
        int out_fd = (i < n-1) ? fdpipe[1] : STDOUT_FILENO;

        // If the segment has its own infile/outfile, we handle it inside launch_process using the seg fields.
        // Launch process and set process group
        bool set_pgid = true;
        pid_t pid = launch_process(pl.segments[i], in_fd, out_fd, pgid, set_pgid);
        if (pid < 0) {
            // Error
            if (in_fd != STDIN_FILENO) close(in_fd);
            if (fdpipe[0] != -1) close(fdpipe[0]);
            if (fdpipe[1] != -1) close(fdpipe[1]);
            return;
        }
        if (pgid == 0) pgid = pid; // set pgid to first child's pid
        pids.push_back(pid);

        // parent closes unused fds
        if (in_fd != STDIN_FILENO) close(in_fd);
        if (out_fd != STDOUT_FILENO) close(out_fd);
        if (fdpipe[0] != -1) in_fd = fdpipe[0];
    }

    // After launching pipeline, set job entry
    Job j;
    j.job_id = next_job_id++;
    j.pgid = pgid;
    j.command_line = line_str;
    j.status = RUNNING;
    if (pl.background) {
        // background job: leave its process group running, do NOT bring terminal to it
        jobs.push_back(j);
        cout << "[" << j.job_id << "] " << pgid << "\n";
    } else {
        // foreground job: give terminal to pgid and wait
        tcsetpgrp(shell_terminal, pgid);
        // Wait for process group
        int status;
        pid_t w;
        do {
            w = waitpid(-pgid, &status, WUNTRACED);
        } while (w > 0 && !WIFEXITED(status) && !WIFSIGNALED(status) && !WIFSTOPPED(status));
        // If stopped, add to job list as stopped
        if (w > 0 && WIFSTOPPED(status)) {
            j.status = STOPPED;
            jobs.push_back(j);
            cout << "\n[" << j.job_id << "] Stopped    " << j.command_line << "\n";
        } else {
            j.status = DONE;
            // we won't add DONE jobs to list, but we can still store and clean up later
        }
        // Return terminal to shell
        tcsetpgrp(shell_terminal, shell_pgid);
    }

    // Reap any finished children (SIGCHLD handler handles but call waitpid non-blocking)
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0) { }
}

// ---------- Main ----------
int main(int argc, char **argv) {
    (void)argc; (void)argv;
    // Initialize shell terminal and pgid
    shell_terminal = STDIN_FILENO;
    shell_pgid = getpid();
    // Put shell in its own process group
    if (setpgid(shell_pgid, shell_pgid) < 0) {
        safe_perror("setpgid");
        // continue
    }
    // Grab control of terminal
    tcsetpgrp(shell_terminal, shell_pgid);
    // Save terminal modes
    tcgetattr(shell_terminal, &shell_tmodes);

    // Install signal handlers
    struct sigaction sa_chld;
    sa_chld.sa_handler = sigchld_handler;
    sigemptyset(&sa_chld.sa_mask);
    sa_chld.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa_chld, nullptr);

    struct sigaction sa_int;
    sa_int.sa_handler = sigint_handler;
    sigemptyset(&sa_int.sa_mask);
    sa_int.sa_flags = SA_RESTART;
    sigaction(SIGINT, &sa_int, nullptr);

    struct sigaction sa_tstp;
    sa_tstp.sa_handler = sigtstp_handler;
    sigemptyset(&sa_tstp.sa_mask);
    sa_tstp.sa_flags = SA_RESTART;
    sigaction(SIGTSTP, &sa_tstp, nullptr);

    // Main loop
    string line;
    while (true) {
        // Print prompt
        char cwd[4096];
        if (getcwd(cwd, sizeof(cwd))) {
            cout << "\033[1;32mmyshell\033[0m:\033[1;34m" << cwd << "\033[0m$ ";
        } else {
            cout << "myshell$ ";
        }
        cout.flush();

        if (!std::getline(cin, line)) {
            cout << "\n";
            break; // EOF (Ctrl-D)
        }
        string trimmed = trim(line);
        if (trimmed.empty()) continue;

        // Parse
        ParsedLine pl = parse_line(trimmed);
        if (pl.segments.empty()) continue;

        // Handle builtins that must run in shell (like cd) - we already do it in handle_builtin inside execute but check early for single builtin
        if (pl.segments.size() == 1) {
            if (pl.segments[0].argv.size() > 0) {
                string cmd = pl.segments[0].argv[0];
                if ((cmd == "cd" || cmd == "exit" || cmd == "jobs" || cmd == "fg" || cmd == "bg" || cmd == "help")
                    && !pl.background && pl.segments[0].infile.empty() && pl.segments[0].outfile.empty()) {
                    // dispatch directly
                    handle_builtin(pl);
                    continue;
                }
            }
        }

        // Execute
        execute_parsed_line(pl, trimmed);

        // Clean up done jobs from job list for tidy output
        remove_done_jobs();
    }

    return 0;
}
