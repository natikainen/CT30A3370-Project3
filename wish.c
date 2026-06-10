#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>
#include <sys/types.h>

#define MAX_PATHS 64
#define MAX_ARGS  128
#define MAX_CMDS  64

static const char error_message[] = "An error has occurred\n";

/* Generic catch-all error used for unexpected failures. */
static void print_error(void) {
    write(STDERR_FILENO, error_message, sizeof(error_message) - 1);
}

/* Write a specific, descriptive error message to stderr. */
static void print_msg(const char *msg) {
    write(STDERR_FILENO, msg, strlen(msg));
}

static char *path[MAX_PATHS];
static int   path_count = 1;

/* The shell starts with "/bin" as its only search path. */
static void init_path(void) {
    path[0] = strdup("/bin");
}

/* Release all stored path entries (used before 'path' replaces them). */
static void free_path(void) {
    for (int i = 0; i < path_count; i++) {
        free(path[i]);
        path[i] = NULL;
    }
    path_count = 0;
}

/* Resolve 'cmd' to an executable path. If it contains a '/', it is treated
 * as a literal path; otherwise each search-path entry is tried in order.
 * Returns a malloc'd path the caller must free, or NULL if not found. */
static char *find_executable(const char *cmd) {
    if (strchr(cmd, '/')) {
        if (access(cmd, X_OK) == 0) {
            return strdup(cmd);
        }
        return NULL;
    }

    for (int i = 0; i < path_count; i++) {
        size_t len = strlen(path[i]) + 1 + strlen(cmd) + 1;
        char  *full = malloc(len);
        if (!full) { print_error(); _exit(1); }
        snprintf(full, len, "%s/%s", path[i], cmd);
        if (access(full, X_OK) == 0) {
            return full;
        }
        free(full);
    }
    return NULL;
}

/* A single parsed command: its argv vector, the argument count, and an
 * optional redirection target filename ('> file'). */
typedef struct {
    char *args[MAX_ARGS];
    int   argc;
    char *redirect;
} Cmd;

/* Tokenize one command segment into a Cmd. Handles a single trailing
 * '> file' redirection and validates it (a command must precede '>',
 * exactly one filename must follow, and nothing may come after it).
 * Returns 0 on success, -1 on a redirection/argument-count error. */
static int parse_cmd(char *str, Cmd *cmd) {
    cmd->argc     = 0;
    cmd->redirect = NULL;
    memset(cmd->args, 0, sizeof(cmd->args));

    char *tok = strtok(str, " \t\r\n");
    while (tok) {
        if (strcmp(tok, ">") == 0) {
            /* '>' with no command before it is invalid. */
            if (cmd->argc == 0) { print_msg("wish: redirection error\n"); return -1; }
            char *filename = strtok(NULL, " \t\r\n");
            /* A redirection must name exactly one output file... */
            if (!filename) { print_msg("wish: redirection error\n"); return -1; }
            char *extra = strtok(NULL, " \t\r\n");
            /* ...and nothing may follow it. */
            if (extra) { print_msg("wish: redirection error\n"); return -1; }
            cmd->redirect = filename;
            break;
        }
        if (cmd->argc >= MAX_ARGS - 1) { print_error(); return -1; }
        cmd->args[cmd->argc++] = tok;
        tok = strtok(NULL, " \t\r\n");
    }
    cmd->args[cmd->argc] = NULL;
    return 0;
}

/* Run an external command in the current (child) process. Sets up output
 * redirection if requested, then execv()s. Any failure here exits the child
 * with _exit(1) so a failed child never returns into the shell loop (this is
 * what prevents a duplicate run of the rest of a batch file). */
static void run_cmd(Cmd *cmd) {
    if (cmd->argc == 0) return;

    char *exec_path = find_executable(cmd->args[0]);
    if (!exec_path) {
        print_msg("wish: command not found\n");
        _exit(1);
    }

    if (cmd->redirect) {
        /* Redirect both stdout and stderr to the target file (truncate). */
        int fd = open(cmd->redirect, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) { print_msg("wish: cannot open output file\n"); _exit(1); }
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        close(fd);
    }

    execv(exec_path, cmd->args);
    /* execv only returns on failure. */
    print_msg("wish: command not found\n");
    free(exec_path);
    _exit(1);
}

/* Handle the built-in commands exit/cd/path. Returns 1 if the command was a
 * built-in (and has been handled), 0 if it should be run as an external
 * command. Built-ins run in the parent process. */
static int handle_builtin(Cmd *cmd) {
    if (cmd->argc == 0) return 1;

    if (strcmp(cmd->args[0], "exit") == 0) {
        if (cmd->argc != 1) { print_msg("wish: exit takes no arguments\n"); return 1; }
        exit(0);
    }

    if (strcmp(cmd->args[0], "cd") == 0) {
        if (cmd->argc != 2) { print_msg("wish: cd requires exactly one argument\n"); return 1; }
        if (chdir(cmd->args[1]) != 0) { print_msg("wish: cd: no such directory\n"); }
        return 1;
    }

    if (strcmp(cmd->args[0], "path") == 0) {
        /* Replace the entire search path with the given arguments. */
        free_path();
        for (int i = 1; i < cmd->argc && path_count < MAX_PATHS; i++) {
            path[path_count++] = strdup(cmd->args[i]);
        }
        return 1;
    }

    return 0;
}

/* Parse and execute one input line, which may contain several '&'-separated
 * commands run in parallel. */
static void process_line(char *line) {
    Cmd   cmds[MAX_CMDS];
    int   ncmds = 0;
    char *segments[MAX_CMDS];

    /* Surround every '>' with spaces so it always tokenizes as its own word,
     * even when written tight against operands (e.g. "ls>out"). The buffer is
     * sized 3x to hold the two extra spaces added per '>'. */
    char *dup = malloc(strlen(line) * 3 + 1);
    if (!dup) { print_error(); return; }
    char *w = dup;
    for (const char *r = line; *r; r++) {
        if (*r == '>') { *w++ = ' '; *w++ = '>'; *w++ = ' '; }
        else           { *w++ = *r; }
    }
    *w = '\0';

    /* Split the line into parallel command segments on '&'. */
    char *seg = strtok(dup, "&");
    while (seg && ncmds < MAX_CMDS) {
        segments[ncmds++] = seg;
        seg = strtok(NULL, "&");
    }

    /* Parse each segment; abort the whole line on any parse error. */
    for (int i = 0; i < ncmds; i++) {
        if (parse_cmd(segments[i], &cmds[i]) < 0) {
            free(dup);
            return;
        }
    }

    /* A lone built-in is handled directly in the parent (no fork). */
    if (ncmds == 1 && handle_builtin(&cmds[0])) {
        free(dup);
        return;
    }

    pid_t pids[MAX_CMDS];
    int   forked = 0;

    /* Launch each command in its own child process. */
    for (int i = 0; i < ncmds; i++) {
        if (cmds[i].argc == 0) continue;

        pid_t pid = fork();
        if (pid < 0) {
            print_error();
            continue;
        }
        if (pid == 0) {
            run_cmd(&cmds[i]);
        }
        pids[forked++] = pid;
    }

    /* Wait for all children before reading the next line. */
    for (int i = 0; i < forked; i++) {
        waitpid(pids[i], NULL, 0);
    }

    free(dup);
}

int main(int argc, char *argv[]) {
    /* The shell accepts at most one argument (an optional batch file). */
    if (argc > 2) {
        print_msg("wish: too many arguments\n");
        exit(1);
    }

    init_path();

    FILE *input = stdin;
    int   interactive = (argc == 1);

    /* In batch mode, read commands from the given file. */
    if (argc == 2) {
        input = fopen(argv[1], "r");
        if (!input) {
            print_msg("wish: cannot open batch file\n");
            exit(1);
        }
    }

    char   *line = NULL;
    size_t  cap  = 0;
    ssize_t len;

    while (1) {
        if (interactive) {
            printf("wish> ");
            fflush(stdout);
        }

        len = getline(&line, &cap, input);
        if (len == -1) break;

        /* Skip blank/whitespace-only lines. */
        char *trimmed = line;
        while (*trimmed == ' ' || *trimmed == '\t') trimmed++;
        if (*trimmed == '\n' || *trimmed == '\0') continue;

        process_line(line);
    }

    free(line);
    if (input != stdin) fclose(input);
    free_path();

    return 0;
}
