/*
 * Created By : Devang Banda
 * Crash Shell
 * -----------
 * A small UNIX shell for Linux/macOS terminals.
 *
 * Features:
 *   - external commands
 *   - built-ins: cd, exit, jobs, fg, bg
 *   - pipelines: a | b | c
 *   - command separators: ;
 *   - background jobs: &
 *   - redirections: <, >, >>
 *   - job control with process groups and terminal handoff
 *
 * Notes:
 *   - minimal quoting support for double quotes only
 *   - no variable expansion, globbing, &&, ||, subshells, 2>, here-docs
 */

#define _POSIX_C_SOURCE 200809L
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>


typedef enum {
    JOB_RUNNING,
    JOB_STOPPED,
    JOB_DONE
} job_state_t;

typedef struct job {
    int id;
    pid_t pgid;
    job_state_t state;
    char *cmdline;
    struct job *next;
} job_t;

static job_t *g_jobs = NULL;
static int g_next_job_id = 1;

static pid_t g_shell_pgid;
static int g_shell_terminal;
static struct termios g_shell_tmodes;
static volatile sig_atomic_t g_sigchld_flag = 0;

static void die(const char *msg) {
    perror(msg);
    exit(EXIT_FAILURE);
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = malloc(n);
    if (!p) {
        die("malloc");
    }
    memcpy(p, s, n);
    return p;
}

static const char *job_state_str(job_state_t state) {
    switch (state) {
        case JOB_RUNNING: return "Running";
        case JOB_STOPPED: return "Stopped";
        case JOB_DONE:    return "Done";
        default:          return "Unknown";
    }
}

static job_t *job_find_by_id(int id) {
    for (job_t *job = g_jobs; job; job = job->next) {
        if (job->id == id) {
            return job;
        }
    }
    return NULL;
}

static job_t *job_find_by_pgid(pid_t pgid) {
    for (job_t *job = g_jobs; job; job = job->next) {
        if (job->pgid == pgid) {
            return job;
        }
    }
    return NULL;
}

static void job_add(pid_t pgid, const char *cmdline, job_state_t state) {
    job_t *job = calloc(1, sizeof(*job));
    if (!job) {
        die("calloc");
    }

    job->id = g_next_job_id++;
    job->pgid = pgid;
    job->state = state;
    job->cmdline = xstrdup(cmdline);
    job->next = g_jobs;
    g_jobs = job;
}

static void job_remove_done(void) {
    job_t **pp = &g_jobs;

    while (*pp) {
        job_t *job = *pp;
        if (job->state == JOB_DONE) {
            *pp = job->next;
            free(job->cmdline);
            free(job);
        } else {
            pp = &job->next;
        }
    }
}

static void builtin_jobs(void) {
    for (job_t *job = g_jobs; job; job = job->next) {
        printf("[%d] (%d) %-7s %s\n", job->id, (int)job->pgid,
               job_state_str(job->state), job->cmdline);
    }
}

static void sigchld_handler(int sig) {
    (void)sig;
    g_sigchld_flag = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sigchld_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    if (sigaction(SIGCHLD, &sa, NULL) < 0) {
        die("sigaction(SIGCHLD)");
    }

    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);
}

static void init_shell_job_control(void) {
    g_shell_terminal = STDIN_FILENO;

    while (tcgetpgrp(g_shell_terminal) != (g_shell_pgid = getpgrp())) {
        kill(-g_shell_pgid, SIGTTIN);
    }

    g_shell_pgid = getpid();
    if (setpgid(g_shell_pgid, g_shell_pgid) < 0 && errno != EACCES) {
        die("setpgid(shell)");
    }

    if (tcsetpgrp(g_shell_terminal, g_shell_pgid) < 0) {
        die("tcsetpgrp(shell)");
    }

    if (tcgetattr(g_shell_terminal, &g_shell_tmodes) < 0) {
        die("tcgetattr");
    }

    install_signal_handlers();
}

static void update_jobs_from_waitpid(void) {
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED | WCONTINUED)) > 0) {
        pid_t pgid = getpgid(pid);
        if (pgid < 0) {
            continue;
        }

        job_t *job = job_find_by_pgid(pgid);
        if (!job) {
            continue;
        }

        if (WIFSTOPPED(status)) {
            job->state = JOB_STOPPED;
        } else if (WIFCONTINUED(status)) {
            job->state = JOB_RUNNING;
        } else if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (kill(-pgid, 0) < 0 && errno == ESRCH) {
                job->state = JOB_DONE;
            }
        }
    }

    g_sigchld_flag = 0;
}

static void wait_for_foreground_job(pid_t pgid) {
    int status;

    for (;;) {
        pid_t result = waitpid(-pgid, &status, WUNTRACED);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        if (WIFSTOPPED(status)) {
            job_t *job = job_find_by_pgid(pgid);
            if (job) {
                job->state = JOB_STOPPED;
            }
            break;
        }

        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            if (kill(-pgid, 0) < 0 && errno == ESRCH) {
                job_t *job = job_find_by_pgid(pgid);
                if (job) {
                    job->state = JOB_DONE;
                }
                break;
            }
        }
    }
}

typedef struct {
    char **argv;
    int argc;
    char *in_file;
    char *out_file;
    bool out_append;
} cmd_t;

typedef struct {
    cmd_t *cmds;
    int ncmd;
    bool background;
} pipeline_t;

typedef struct {
    char **items;
    int count;
} token_list_t;

typedef struct {
    pipeline_t *pipelines;
    int count;
} line_ast_t;

static void free_cmd(cmd_t *cmd) {
    if (!cmd) {
        return;
    }

    for (int i = 0; i < cmd->argc; ++i) {
        free(cmd->argv[i]);
    }
    free(cmd->argv);
    free(cmd->in_file);
    free(cmd->out_file);
    memset(cmd, 0, sizeof(*cmd));
}

static void free_pipeline(pipeline_t *pipeline) {
    if (!pipeline) {
        return;
    }

    for (int i = 0; i < pipeline->ncmd; ++i) {
        free_cmd(&pipeline->cmds[i]);
    }
    free(pipeline->cmds);
    memset(pipeline, 0, sizeof(*pipeline));
}

static void free_tokens(token_list_t *tokens) {
    for (int i = 0; i < tokens->count; ++i) {
        free(tokens->items[i]);
    }
    free(tokens->items);
    tokens->items = NULL;
    tokens->count = 0;
}

static void free_line_ast(line_ast_t *ast) {
    for (int i = 0; i < ast->count; ++i) {
        free_pipeline(&ast->pipelines[i]);
    }
    free(ast->pipelines);
    ast->pipelines = NULL;
    ast->count = 0;
}

static void push_token(token_list_t *tokens, const char *start, size_t len) {
    char **new_items = realloc(tokens->items, sizeof(char *) * (tokens->count + 1));
    if (!new_items) {
        die("realloc tokens");
    }
    tokens->items = new_items;

    char *token = malloc(len + 1);
    if (!token) {
        die("malloc token");
    }
    memcpy(token, start, len);
    token[len] = '\0';

    tokens->items[tokens->count++] = token;
}

static token_list_t tokenize(const char *line) {
    token_list_t tokens = {0};
    const char *p = line;

    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            ++p;
        }

        if (!*p) {
            break;
        }

        if (*p == '|' || *p == ';' || *p == '&' || *p == '<') {
            push_token(&tokens, p, 1);
            ++p;
            continue;
        }

        if (*p == '>') {
            if (*(p + 1) == '>') {
                push_token(&tokens, p, 2);
                p += 2;
            } else {
                push_token(&tokens, p, 1);
                ++p;
            }
            continue;
        }

        if (*p == '"') {
            ++p;
            const char *start = p;
            while (*p && *p != '"') {
                ++p;
            }
            push_token(&tokens, start, (size_t)(p - start));
            if (*p == '"') {
                ++p;
            }
            continue;
        }

        const char *start = p;
        while (*p && !isspace((unsigned char)*p) &&
               *p != '|' && *p != ';' && *p != '&' && *p != '<' && *p != '>') {
            ++p;
        }
        push_token(&tokens, start, (size_t)(p - start));
    }

    return tokens;
}

static bool token_is(const char *token, const char *op) {
    return strcmp(token, op) == 0;
}

static void cmd_add_arg(cmd_t *cmd, const char *arg) {
    char **new_argv = realloc(cmd->argv, sizeof(char *) * (cmd->argc + 2));
    if (!new_argv) {
        die("realloc argv");
    }
    cmd->argv = new_argv;
    cmd->argv[cmd->argc++] = xstrdup(arg);
    cmd->argv[cmd->argc] = NULL;
}

static pipeline_t parse_pipeline_segment(char **items, int start, int end) {
    pipeline_t pipeline = {0};
    int ncmd = 1;

    for (int i = start; i < end; ++i) {
        if (token_is(items[i], "|")) {
            ++ncmd;
        }
    }

    pipeline.cmds = calloc((size_t)ncmd, sizeof(cmd_t));
    if (!pipeline.cmds) {
        die("calloc cmds");
    }
    pipeline.ncmd = ncmd;

    int cmd_index = 0;
    for (int i = start; i < end; ++i) {
        if (token_is(items[i], "|")) {
            ++cmd_index;
            continue;
        }

        cmd_t *cmd = &pipeline.cmds[cmd_index];

        if (token_is(items[i], "<")) {
            if (i + 1 < end) {
                cmd->in_file = xstrdup(items[++i]);
            }
            continue;
        }

        if (token_is(items[i], ">") || token_is(items[i], ">>")) {
            cmd->out_append = token_is(items[i], ">>");
            if (i + 1 < end) {
                cmd->out_file = xstrdup(items[++i]);
            }
            continue;
        }

        cmd_add_arg(cmd, items[i]);
    }

    return pipeline;
}

static line_ast_t parse_line(const token_list_t *tokens) {
    line_ast_t ast = {0};
    int i = 0;

    while (i < tokens->count) {
        int segment_start = i;
        int segment_end = i;

        while (segment_end < tokens->count && !token_is(tokens->items[segment_end], ";")) {
            ++segment_end;
        }

        bool background = false;
        int content_end = segment_end;
        if (content_end > segment_start && token_is(tokens->items[content_end - 1], "&")) {
            background = true;
            --content_end;
        }

        pipeline_t pipeline = parse_pipeline_segment(tokens->items, segment_start, content_end);
        pipeline.background = background;

        pipeline_t *new_pipelines = realloc(ast.pipelines, sizeof(pipeline_t) * (ast.count + 1));
        if (!new_pipelines) {
            die("realloc pipelines");
        }
        ast.pipelines = new_pipelines;
        ast.pipelines[ast.count++] = pipeline;

        i = (segment_end < tokens->count && token_is(tokens->items[segment_end], ";"))
                ? segment_end + 1
                : segment_end;
    }

    return ast;
}

static bool is_builtin(const cmd_t *cmd) {
    if (cmd->argc == 0) {
        return false;
    }

    const char *name = cmd->argv[0];
    return strcmp(name, "cd") == 0 ||
           strcmp(name, "exit") == 0 ||
           strcmp(name, "jobs") == 0 ||
           strcmp(name, "fg") == 0 ||
           strcmp(name, "bg") == 0;
}

static int parse_job_id(const char *text) {
    if (!text) {
        return -1;
    }

    if (text[0] == '%') {
        ++text;
    }

    if (!*text) {
        return -1;
    }

    for (const char *p = text; *p; ++p) {
        if (!isdigit((unsigned char)*p)) {
            return -1;
        }
    }

    return atoi(text);
}

static void bring_job_foreground(job_t *job, bool send_continue) {
    if (!job) {
        return;
    }

    if (tcsetpgrp(g_shell_terminal, job->pgid) < 0) {
        perror("tcsetpgrp(fg)");
        return;
    }

    if (send_continue) {
        if (kill(-job->pgid, SIGCONT) < 0) {
            perror("kill(SIGCONT)");
        } else {
            job->state = JOB_RUNNING;
        }
    }

    wait_for_foreground_job(job->pgid);

    if (tcsetpgrp(g_shell_terminal, g_shell_pgid) < 0) {
        perror("tcsetpgrp(shell restore)");
    }
    if (tcgetattr(g_shell_terminal, &g_shell_tmodes) == 0) {
        tcsetattr(g_shell_terminal, TCSADRAIN, &g_shell_tmodes);
    }
}

static void continue_job_background(job_t *job) {
    if (!job) {
        return;
    }

    if (kill(-job->pgid, SIGCONT) < 0) {
        perror("kill(SIGCONT)");
        return;
    }

    job->state = JOB_RUNNING;
    printf("[%d] (%d) continued in background\n", job->id, (int)job->pgid);
}

static void run_builtin(cmd_t *cmd) {
    const char *name = cmd->argv[0];

    if (strcmp(name, "cd") == 0) {
        const char *path = (cmd->argc >= 2) ? cmd->argv[1] : getenv("HOME");
        if (!path) {
            path = "/";
        }
        if (chdir(path) < 0) {
            perror("cd");
        }
        return;
    }

    if (strcmp(name, "exit") == 0) {
        exit(EXIT_SUCCESS);
    }

    if (strcmp(name, "jobs") == 0) {
        job_remove_done();
        builtin_jobs();
        return;
    }

    if (strcmp(name, "fg") == 0) {
        int id = (cmd->argc >= 2) ? parse_job_id(cmd->argv[1]) : -1;
        if (id < 0) {
            fprintf(stderr, "fg: usage: fg %%jobid\n");
            return;
        }

        job_t *job = job_find_by_id(id);
        if (!job) {
            fprintf(stderr, "fg: no such job\n");
            return;
        }

        bring_job_foreground(job, true);
        return;
    }

    if (strcmp(name, "bg") == 0) {
        int id = (cmd->argc >= 2) ? parse_job_id(cmd->argv[1]) : -1;
        if (id < 0) {
            fprintf(stderr, "bg: usage: bg %%jobid\n");
            return;
        }

        job_t *job = job_find_by_id(id);
        if (!job) {
            fprintf(stderr, "bg: no such job\n");
            return;
        }

        continue_job_background(job);
    }
}

static void setup_redirections(const cmd_t *cmd) {
    if (cmd->in_file) {
        int fd = open(cmd->in_file, O_RDONLY);
        if (fd < 0) {
            die("open input");
        }
        if (dup2(fd, STDIN_FILENO) < 0) {
            die("dup2 input");
        }
        close(fd);
    }

    if (cmd->out_file) {
        int flags = O_WRONLY | O_CREAT | (cmd->out_append ? O_APPEND : O_TRUNC);
        int fd = open(cmd->out_file, flags, 0644);
        if (fd < 0) {
            die("open output");
        }
        if (dup2(fd, STDOUT_FILENO) < 0) {
            die("dup2 output");
        }
        close(fd);
    }
}

static void exec_pipeline(pipeline_t *pipeline, const char *cmdline) {
    if (pipeline->ncmd == 0) {
        return;
    }

    if (pipeline->ncmd == 1 && pipeline->cmds[0].argc == 0) {
        return;
    }

    if (pipeline->ncmd == 1 && !pipeline->background && is_builtin(&pipeline->cmds[0])) {
        run_builtin(&pipeline->cmds[0]);
        return;
    }

    int num_pipes = pipeline->ncmd - 1;
    int pipefds[2 * (num_pipes > 0 ? num_pipes : 1)];

    for (int i = 0; i < num_pipes; ++i) {
        if (pipe(&pipefds[2 * i]) < 0) {
            die("pipe");
        }
    }

    pid_t pgid = 0;
    sigset_t block_mask;
    sigset_t prev_mask;
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGCHLD);

    if (sigprocmask(SIG_BLOCK, &block_mask, &prev_mask) < 0) {
        die("sigprocmask block");
    }

    for (int i = 0; i < pipeline->ncmd; ++i) {
        pid_t pid = fork();
        if (pid < 0) {
            die("fork");
        }

        if (pid == 0) {
            signal(SIGINT, SIG_DFL);
            signal(SIGQUIT, SIG_DFL);
            signal(SIGTSTP, SIG_DFL);
            signal(SIGTTIN, SIG_DFL);
            signal(SIGTTOU, SIG_DFL);
            signal(SIGCHLD, SIG_DFL);

            if (pgid == 0) {
                pgid = getpid();
            }
            if (setpgid(0, pgid) < 0) {
                perror("setpgid(child)");
                _exit(1);
            }

            if (!pipeline->background) {
                tcsetpgrp(g_shell_terminal, pgid);
            }

            if (i > 0) {
                if (dup2(pipefds[2 * (i - 1)], STDIN_FILENO) < 0) {
                    perror("dup2(pipe in)");
                    _exit(1);
                }
            }
            if (i < pipeline->ncmd - 1) {
                if (dup2(pipefds[2 * i + 1], STDOUT_FILENO) < 0) {
                    perror("dup2(pipe out)");
                    _exit(1);
                }
            }

            for (int k = 0; k < 2 * num_pipes; ++k) {
                close(pipefds[k]);
            }

            setup_redirections(&pipeline->cmds[i]);

            if (pipeline->cmds[i].argc == 0) {
                _exit(0);
            }

            execvp(pipeline->cmds[i].argv[0], pipeline->cmds[i].argv);
            perror("execvp");
            _exit(127);
        }

        if (pgid == 0) {
            pgid = pid;
        }
        if (setpgid(pid, pgid) < 0 && errno != EACCES) {
            perror("setpgid(parent)");
        }
    }

    for (int k = 0; k < 2 * num_pipes; ++k) {
        close(pipefds[k]);
    }

    job_add(pgid, cmdline, JOB_RUNNING);
    job_t *job = job_find_by_pgid(pgid);

    if (sigprocmask(SIG_SETMASK, &prev_mask, NULL) < 0) {
        die("sigprocmask restore");
    }

    if (!job) {
        return;
    }

    if (pipeline->background) {
        printf("[%d] (%d) %s\n", job->id, (int)job->pgid, job->cmdline);
        tcsetpgrp(g_shell_terminal, g_shell_pgid);
    } else {
        bring_job_foreground(job, false);
    }
}

static char *trim_whitespace(char *s) {
    while (*s && isspace((unsigned char)*s)) {
        ++s;
    }

    if (*s == '\0') {
        return s;
    }

    char *end = s + strlen(s) - 1;
    while (end > s && isspace((unsigned char)*end)) {
        --end;
    }
    end[1] = '\0';
    return s;
}

int main(void) {
    init_shell_job_control();

    char *line = NULL;
    size_t cap = 0;

    while (1) {
        if (g_sigchld_flag) {
            update_jobs_from_waitpid();
            job_remove_done();
        }

        printf("crash$ ");
        fflush(stdout);

        ssize_t nread = getline(&line, &cap, stdin);
        if (nread < 0) {
            if (feof(stdin)) {
                printf("\n");
            }
            break;
        }

        char *clean = trim_whitespace(line);
        if (*clean == '\0') {
            continue;
        }

        token_list_t tokens = tokenize(clean);
        if (tokens.count == 0) {
            free_tokens(&tokens);
            continue;
        }

        line_ast_t ast = parse_line(&tokens);
        for (int i = 0; i < ast.count; ++i) {
            exec_pipeline(&ast.pipelines[i], clean);
            if (g_sigchld_flag) {
                update_jobs_from_waitpid();
            }
        }

        free_line_ast(&ast);
        free_tokens(&tokens);
    }

    free(line);
    return 0;
}
