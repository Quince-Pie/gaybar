#include "completions.h"
#include "args.h"
#include "diag.h"
#include "help.h"
#include "suggest.h"
#include <stdio.h>
#include <string.h>

static const char *const bash_completion_parts[] = {
    "_gaybar() {\n"
    "    local cur prev words cword\n"
    "    if declare -F _init_completion >/dev/null 2>&1; then\n"
    "        _init_completion -n = || return\n"
    "    else\n"
    "        COMPREPLY=()\n"
    "        cur=\"${COMP_WORDS[COMP_CWORD]}\"\n"
    "        prev=\"${COMP_WORDS[COMP_CWORD-1]}\"\n"
    "        words=(\"${COMP_WORDS[@]}\")\n"
    "        cword=$COMP_CWORD\n"
    "    fi\n"
    "\n"
    "    local subcmd=\"\"\n"
    "    local i\n"
    "    for ((i = 1; i < cword; i++)); do\n"
    "        case \"${words[i]}\" in\n"
    "            run|check|check-config|reload|wallpaper|inspect|init|preview|completions|help)\n"
    "                subcmd=\"${words[i]}\"\n"
    "                break\n"
    "                ;;\n"
    "        esac\n"
    "    done\n"
    "\n"
    "    case \"$prev\" in\n"
    "        -c|--config|--render-node|--sample-node|--socket|-s|--cpu-source|--memory-source)\n"
    "            COMPREPLY=($(compgen -f -- \"$cur\"))\n"
    "            return 0\n"
    "            ;;\n"
    "        --renderer)\n"
    "            COMPREPLY=($(compgen -W \"auto graphite-vulkan software-sdr\" -- \"$cur\"))\n"
    "            return 0\n"
    "            ;;\n"
    "        --color)\n"
    "            COMPREPLY=($(compgen -W \"auto always never\" -- \"$cur\"))\n"
    "            return 0\n"
    "            ;;\n"
    "        -t|--template)\n"
    "            COMPREPLY=($(compgen -W \"default mpd workspace minimal\" -- \"$cur\"))\n"
    "            return 0\n"
    "            ;;\n"
    "    esac\n"
    "\n"
    "    if [[ -z \"$subcmd\" ]]; then\n"
    "        if [[ \"$cur\" == -* ]]; then\n"
    "            COMPREPLY=($(compgen -W \"-c --config -o --output -b --bar --renderer --color -v "
    "--verbose -h --help -V --version\" -- \"$cur\"))\n"
    "        else\n"
    "            COMPREPLY=($(compgen -W \"run check reload wallpaper inspect init preview "
    "completions "
    "help\" -- \"$cur\"))\n"
    "        fi\n"
    "        return 0\n"
    "    fi\n",
    "\n"
    "    case \"$subcmd\" in\n"
    "        run)\n"
    "            if [[ \"$cur\" == -* ]]; then\n"
    "                COMPREPLY=($(compgen -W \"-c --config -o --output -b --bar --renderer "
    "--graphite-vulkan --software-sdr --duration --seconds --buffers --arena-bytes --gpu-bytes "
    "--cache-bytes -v --verbose --color -h --help\" -- \"$cur\"))\n"
    "            else\n"
    "                COMPREPLY=($(compgen -f -X '!*.kdl' -- \"$cur\") $(compgen -d -- "
    "\"$cur\"))\n"
    "            fi\n"
    "            ;;\n"
    "        check|check-config)\n"
    "            if [[ \"$cur\" == -* ]]; then\n"
    "                COMPREPLY=($(compgen -W \"-c --config -o --output -b --bar --winners "
    "--no-winners --preflight --no-preflight --allow-missing-files --gpu-buffers --render-node "
    "--sample-node --present-test-frame --description --make --model --gpu-bytes --budget-bytes "
    "--input-bytes --timeout --timeout-ms --color -h --help\" -- \"$cur\"))\n"
    "            else\n"
    "                COMPREPLY=($(compgen -f -X '!*.kdl' -- \"$cur\") $(compgen -d -- "
    "\"$cur\"))\n"
    "            fi\n"
    "            ;;\n"
    "        wallpaper) COMPREPLY=($(compgen -W 'next --socket -s --help' -- \"$cur\"));;\n"
    "        reload)\n"
    "            COMPREPLY=($(compgen -W \"-s --socket --wait --async -j --json --timeout "
    "--timeout-ms --color -h --help\" -- \"$cur\"))\n"
    "            ;;\n"
    "        inspect)\n"
    "            if [[ \"$cur\" == -* ]]; then\n"
    "                COMPREPLY=($(compgen -W \"-j --json -s --socket -o --output -b --bar "
    "--timeout --timeout-ms --interval-ms --snapshot-bytes --output-bytes --model-bytes "
    "--memory-pages --color -h --help\" -- \"$cur\"))\n"
    "            else\n"
    "                COMPREPLY=($(compgen -W \"status outputs providers frames ring semantics all "
    "cpu memory\" -- \"$cur\"))\n"
    "            fi\n"
    "            ;;\n"
    "        init)\n"
    "            if [[ \"$cur\" == -* ]]; then\n"
    "                COMPREPLY=($(compgen -W \"-t --template -f --force -p --print --color -h "
    "--help\" -- \"$cur\"))\n"
    "            else\n"
    "                COMPREPLY=($(compgen -f -- \"$cur\"))\n"
    "            fi\n"
    "            ;;\n"
    "        preview)\n"
    "            COMPREPLY=($(compgen -W \"--software-sdr --live --text -o --output --seconds "
    "--height --family --font-size --locale --foreground --background --interval-ms --cpu-source "
    "--memory-source --buffers --arena-bytes --cache-bytes --color -h --help\" -- \"$cur\"))\n"
    "            ;;\n"
    "        completions)\n"
    "            COMPREPLY=($(compgen -W \"bash zsh fish -h --help\" -- \"$cur\"))\n"
    "            ;;\n"
    "        help)\n"
    "            COMPREPLY=($(compgen -W \"run check reload wallpaper inspect init preview "
    "completions\" -- "
    "\"$cur\"))\n"
    "            ;;\n"
    "    esac\n"
    "}\n"
    "complete -F _gaybar gaybar\n",
    nullptr};

static const char *const zsh_completion_parts[] = {
    "#compdef gaybar\n"
    "\n"
    "_gaybar() {\n"
    "  local context state state_descr line\n"
    "  typeset -A opt_args\n"
    "\n"
    "  _arguments -C \\\n"
    "    '(-c --config)'{-c+,--config=}'[configuration file]:KDL file:_files -g \"*.kdl\"' \\\n"
    "    '(-o --output)'{-o+,--output=}'[restrict to Wayland output]:output name:' \\\n"
    "    '(-b --bar)'{-b+,--bar=}'[restrict to named bar]:bar name:' \\\n"
    "    '--renderer=[renderer override]:mode:(auto graphite-vulkan software-sdr)' \\\n"
    "    '--color=[colorize output]:when:(auto always never)' \\\n"
    "    '(-v --verbose)'{-v,--verbose}'[show startup notes]' \\\n"
    "    '(: * -)'{-h,--help}'[print help]' \\\n"
    "    '(: * -)'{-V,--version}'[print version]' \\\n"
    "    '1:command:->cmds' \\\n"
    "    '*::arg:->args'\n"
    "\n"
    "  case $state in\n"
    "    cmds)\n"
    "      local -a commands=(\n"
    "        'run:Run configured Wayland bar (default)'\n"
    "        'check:Validate config, selector winners, and AOT/scene preflight'\n"
    "        'reload:Reload a running bar transactionally over control socket'\n"
    "        'wallpaper:Advance the wallpaper playlists'\n"
    "        'inspect:Query live bar state or standalone WAMR provider models'\n"
    "        'init:Create starter configuration in ~/.config/gaybar/'\n"
    "        'preview:Display diagnostic Wayland layer surface'\n"
    "        'completions:Print shell completion script'\n"
    "        'help:Print command help'\n"
    "      )\n"
    "      _describe -t commands 'gaybar command' commands\n"
    "      ;;\n"
    "    args)\n"
    "      case $line[1] in\n"
    "        run)\n"
    "          _arguments \\\n"
    "            '(-c --config)'{-c+,--config=}'[configuration file]:file:_files -g \"*.kdl\"' "
    "\\\n"
    "            '(-o --output)'{-o+,--output=}'[Wayland output]:output:' \\\n"
    "            '(-b --bar)'{-b+,--bar=}'[named bar]:bar:' \\\n"
    "            '--renderer=[renderer mode]:mode:(auto graphite-vulkan software-sdr)' \\\n"
    "            '--graphite-vulkan[use Skia Graphite Vulkan]' \\\n"
    "            '--software-sdr[use Software F16 renderer]' \\\n"
    "            '--duration=[session duration]:duration:' \\\n"
    "            '--seconds=[session seconds]:seconds:' \\\n"
    "            '--buffers=[swapchain buffers]:count:' \\\n"
    "            '--arena-bytes=[software raster arena]:size:' \\\n"
    "            '--gpu-bytes=[Vulkan memory cap]:size:' \\\n"
    "            '--cache-bytes=[glyph/scene cache cap]:size:' \\\n"
    "            '(-v --verbose)'{-v,--verbose}'[verbose notes]' \\\n"
    "            '--color=[colorize output]:when:(auto always never)' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]' \\\n"
    "            '::config file:_files -g \"*.kdl\"'\n"
    "          ;;\n",
    "        check|check-config)\n"
    "          _arguments \\\n"
    "            '(-c --config)'{-c+,--config=}'[configuration file]:file:_files -g \"*.kdl\"' "
    "\\\n"
    "            '(-o --output)'{-o+,--output=}'[simulate monitor name]:output:' \\\n"
    "            '(-b --bar)'{-b+,--bar=}'[bar name]:bar:' \\\n"
    "            '--winners[show winning declarations]' \\\n"
    "            '--no-winners[suppress winning declarations]' \\\n"
    "            '--preflight[run AOT & grant preflight]' \\\n"
    "            '--no-preflight[skip AOT & grant preflight]' \\\n"
    "            '--allow-missing-files[ignore uncreated relative files]' \\\n"
    "            '--gpu-buffers[verify live DMA-BUF & Graphite import]' \\\n"
    "            '--render-node=[DRM render node]:path:_files' \\\n"
    "            '--sample-node=[DRM sample node]:path:_files' \\\n"
    "            '--present-test-frame[collect presentation witness]' \\\n"
    "            '--timeout=[preflight deadline]:duration:' \\\n"
    "            '--color=[colorize output]:when:(auto always never)' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]' \\\n"
    "            '::config file:_files -g \"*.kdl\"'\n"
    "          ;;\n"
    "        wallpaper) _arguments '1:action:(next)' '(-s --socket)'{-s+,--socket=}'[control "
    "socket]:path:_files';;\n"
    "        reload)\n"
    "          _arguments \\\n"
    "            '(-s --socket)'{-s+,--socket=}'[control socket]:path:_files' \\\n"
    "            '--wait[wait for transactional publication]' \\\n"
    "            '--async[queue reload without waiting]' \\\n"
    "            '(-j --json)'{-j,--json}'[emit JSON outcome]' \\\n"
    "            '--timeout=[control deadline]:duration:' \\\n"
    "            '--color=[colorize output]:when:(auto always never)' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]'\n"
    "          ;;\n"
    "        inspect)\n"
    "          _arguments \\\n"
    "            '(-j --json)'{-j,--json}'[emit JSON]' \\\n"
    "            '(-s --socket)'{-s+,--socket=}'[control socket]:path:_files' \\\n"
    "            '(-o --output)'{-o+,--output=}'[output filter]:output:' \\\n"
    "            '(-b --bar)'{-b+,--bar=}'[bar filter]:bar:' \\\n"
    "            '--timeout=[control deadline]:duration:' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]' \\\n"
    "            '*:topic:(status outputs providers frames ring semantics all cpu memory)'\n"
    "          ;;\n"
    "        init)\n"
    "          _arguments \\\n"
    "            '(-t --template)'{-t+,--template=}'[starter template]:template:(default mpd "
    "workspace minimal)' \\\n"
    "            '(-f --force)'{-f,--force}'[overwrite existing file]' \\\n"
    "            '(-p --print)'{-p,--print}'[print template to stdout]' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]' \\\n"
    "            '::destination file:_files'\n"
    "          ;;\n"
    "        preview)\n"
    "          _arguments \\\n"
    "            '--software-sdr[software renderer]' \\\n"
    "            '--live[live CPU & memory preview]' \\\n"
    "            '--text=[static text]:text:' \\\n"
    "            '(-o --output)'{-o+,--output=}'[Wayland output]:output:' \\\n"
    "            '--seconds=[duration]:seconds:' \\\n"
    "            '--height=[surface height]:pixels:' \\\n"
    "            '--family=[font family]:family:' \\\n"
    "            '--font-size=[font size]:pt:' \\\n"
    "            '(-h --help)'{-h,--help}'[print help]'\n"
    "          ;;\n"
    "        completions)\n"
    "          _arguments '1:shell:(bash zsh fish)'\n"
    "          ;;\n"
    "      esac\n"
    "      ;;\n"
    "  esac\n"
    "}\n"
    "\n"
    "_gaybar \"$@\"\n",
    nullptr};

static const char *const fish_completion_parts[] = {
    "set -l __gaybar_cmds run check check-config reload wallpaper inspect init preview completions "
    "help\n"
    "\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a run -d \"Run "
    "configured bar\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a check -d "
    "\"Validate config & preflight\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a reload -d "
    "\"Reload running bar transactionally\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a inspect -d "
    "\"Inspect live bar or WAMR module\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a init -d \"Create "
    "starter config.kdl\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a preview -d "
    "\"Display diagnostic layer surface\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a completions -d "
    "\"Print shell completions\"\n"
    "\n"
    "complete -c gaybar -s c -l config -r -F -d \"Configuration file\"\n"
    "complete -c gaybar -s o -l output -r -d \"Wayland output name\"\n"
    "complete -c gaybar -s b -l bar -r -d \"Named bar\"\n"
    "complete -c gaybar -l renderer -x -a \"auto graphite-vulkan software-sdr\" -d \"Renderer "
    "override\"\n"
    "complete -c gaybar -l color -x -a \"auto always never\" -d \"Colorize output\"\n"
    "complete -c gaybar -s v -l verbose -d \"Verbose notes\"\n"
    "complete -c gaybar -s h -l help -d \"Print help\"\n"
    "complete -c gaybar -s V -l version -d \"Print version\"\n"
    "\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from check check-config\" -l winners -d \"Show "
    "winning rules\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from check check-config\" -l no-winners -d "
    "\"Hide winning rules\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from check check-config\" -l no-preflight -d "
    "\"Skip AOT/grant preflight\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from check check-config\" -l gpu-buffers -d "
    "\"Verify DMA-BUF & Graphite\"\n"
    "complete -c gaybar -n \"not __fish_seen_subcommand_from $__gaybar_cmds\" -a wallpaper -d "
    "'Advance the wallpaper playlists'\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from wallpaper\" -a next\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from wallpaper\" -s s -l socket -r -F\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from reload\" -s s -l socket -r -F -d "
    "\"Control socket\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from reload\" -l wait -d \"Wait for "
    "publication\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from reload\" -l async -d \"Queue reload "
    "without waiting\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from reload inspect\" -s j -l json -d \"Emit "
    "JSON\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from inspect\" -f -a \"status outputs "
    "providers frames ring semantics all cpu memory\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from init\" -s t -l template -x -a \"default "
    "mpd workspace minimal\" -d \"Template\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from init\" -s f -l force -d \"Overwrite "
    "existing file\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from init\" -s p -l print -d \"Print template "
    "to stdout\"\n"
    "complete -c gaybar -n \"__fish_seen_subcommand_from completions\" -f -a \"bash zsh fish\"\n",
    nullptr};

int gb_cli_completions_command(int argc, char *const *argv)
{
    struct gb_cli_cursor cur;
    gb_cli_cursor_init(&cur, argc, argv, 2, GB_CMD_COMPLETIONS, "gaybar completions",
                       "gaybar completions <bash|zsh|fish>", nullptr, 0);
    const char *shell = nullptr;
    for (;;) {
        uint16_t id = 0;
        const char *opt = nullptr, *val = nullptr;
        enum gb_cli_step st = gb_cli_next(&cur, &id, &opt, &val);
        if (st == GB_CLI_END)
            break;
        if (st == GB_CLI_ERR)
            return 2;
        if (st == GB_CLI_HELP_SHORT || st == GB_CLI_HELP_LONG) {
            gb_cli_print_help(stdout, GB_CMD_COMPLETIONS, st == GB_CLI_HELP_LONG);
            return 0;
        }
        if (st == GB_CLI_POS) {
            if (shell) {
                gb_diag_error("unexpected extra argument '%s' for 'gaybar completions'", val);
                return 2;
            }
            shell = val;
        }
    }
    if (!shell) {
        gb_diag_error("missing required <SHELL> argument for 'gaybar completions' [possible "
                      "values: bash, zsh, fish]");
        gb_diag_tip("run 'gaybar completions zsh' or 'gaybar completions --help'");
        return 2;
    }
    const char *const *parts = nullptr;
    if (!strcmp(shell, "bash"))
        parts = bash_completion_parts;
    else if (!strcmp(shell, "zsh"))
        parts = zsh_completion_parts;
    else if (!strcmp(shell, "fish"))
        parts = fish_completion_parts;
    else {
        static const char *const shells[] = {"bash", "zsh", "fish"};
        const char *hint = gb_cli_suggest(shell, shells, 3);
        gb_diag_error("unsupported shell '%s' [possible values: bash, zsh, fish]", shell);
        if (hint)
            gb_diag_tip("did you mean '%s'?", hint);
        return 2;
    }
    for (size_t i = 0; parts[i]; ++i) {
        if (fputs(parts[i], stdout) == EOF) {
            gb_diag_error("failed to write completion script to stdout");
            return 1;
        }
    }
    if (fflush(stdout) == EOF || ferror(stdout)) {
        gb_diag_error("failed to write completion script to stdout");
        return 1;
    }
    return 0;
}
