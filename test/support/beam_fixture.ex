defmodule DesktopWebview.BeamFixture do
  @moduledoc false

  def unique_id(prefix) do
    "#{prefix}-#{System.unique_integer([:positive])}"
  end

  def start_single_instance_host!(prefix) do
    ctx = write_instance_ini!(unique_id(prefix))

    {:ok, launcher} =
      DesktopWebview.Launcher.start(
        test_rpc: false,
        lifetime: :reconnect,
        extra_args: ["--edw-config=#{ctx.ini}", "--edw-instance-id=#{ctx.instance_id}"]
      )

    attach_transport!(launcher.listen_port)

    ExUnit.Callbacks.on_exit(fn ->
      stop_host(launcher)
      File.rm_rf(ctx.dir)
    end)

    {launcher, %{id: ctx.instance_id, ini: ctx.ini, dir: ctx.dir}}
  end

  def attach_transport!(listen_port) do
    if pid = Process.whereis(DesktopWebview.Transport) do
      Process.unlink(pid)
      GenServer.stop(pid, :normal, 1000)
    end

    {:ok, pid} = DesktopWebview.Transport.start_link([])
    Process.unlink(pid)
    assert_connect!(listen_port)
  end

  def stop_host(launcher) do
    DesktopWebview.Launcher.stop(launcher)
  rescue
    _ -> :ok
  end

  defp assert_connect!(listen_port) do
    {:ok, _caps} = DesktopWebview.Transport.connect("127.0.0.1", listen_port)
  end

  def write_instance_ini!(instance_id, instances \\ "single") do
    dir = tmp_dir("edw-inst-#{instance_id}")
    ini = Path.join(dir, "edw.ini")

    File.write!(ini, """
    [lifetime]
    instances = #{instances}
    instance_id = #{instance_id}
    """)

    %{dir: dir, ini: ini, instance_id: instance_id}
  end

  def tmp_dir(prefix) do
    dir =
      Path.join(
        System.tmp_dir!(),
        "#{prefix}-#{System.unique_integer([:positive])}"
      )

    File.mkdir_p!(dir)
    dir
  end

  def erl_call_path do
    root = :code.root_dir() |> List.to_string()

    [
      Path.join(root, "erts-*/bin/erl_call"),
      Path.join(root, "lib/erl_interface-*/bin/erl_call")
    ]
    |> Enum.flat_map(&Path.wildcard/1)
    |> List.first()
  end

  def erts_dir do
    root = :code.root_dir() |> List.to_string()
    Path.wildcard(Path.join(root, "erts-*")) |> List.first()
  end

  def ensure_distributed!(cookie) when is_atom(cookie) do
    unless Node.alive?() do
      ensure_epmd!()
      name = :"edw_e2e_#{System.unique_integer([:positive])}@127.0.0.1"
      start_longnames!(name)
    end

    Node.set_cookie(cookie)
    Node.self()
  end

  defp ensure_epmd! do
    case :os.find_executable(~c"epmd") do
      false ->
        raise "epmd not found on PATH"

      path ->
        start_epmd(List.to_string(path))
    end
  end

  defp start_epmd(path) do
    case :os.type() do
      {:win32, _} ->
        # Windows `epmd -daemon` stays attached; do not wait on System.cmd.
        _port =
          Port.open(
            {:spawn_executable, String.to_charlist(path)},
            [:hide, args: [~c"-daemon"]]
          )

        Process.sleep(200)

      _ ->
        System.cmd(path, ["-daemon"], stderr_to_stdout: true)
    end
  end

  defp start_longnames!(name, attempts \\ 20) do
    case Node.start(name, :longnames) do
      {:ok, _} ->
        :ok

      {:error, {:already_started, _}} ->
        :ok

      {:error, _reason} when attempts > 1 ->
        Process.sleep(50)
        start_longnames!(name, attempts - 1)

      {:error, reason} ->
        raise "Node.start(#{inspect(name)}) failed: #{inspect(reason)}"
    end
  end

  def write_rpc_release!(beam_dir, opts) do
    node = Keyword.fetch!(opts, :node)
    cookie = Keyword.fetch!(opts, :cookie)
    File.mkdir_p!(Path.join(beam_dir, "releases/0.1.0"))
    File.mkdir_p!(Path.join(beam_dir, "bin"))
    File.write!(Path.join(beam_dir, "releases/COOKIE"), "#{cookie}\n")

    File.write!(
      Path.join(beam_dir, "releases/start_erl.data"),
      "0.0 0.1.0\n"
    )

    File.write!(
      Path.join(beam_dir, "releases/0.1.0/vm.args"),
      "-name #{node}\n-setcookie #{cookie}\n"
    )

    beam_dir
  end

  def write_restart_fixture!(root, opts \\ []) do
    always_fail? = Keyword.get(opts, :always_fail, false)
    stay_up? = Keyword.get(opts, :stay_up, false)
    bin = Path.join(root, "bin")
    File.mkdir_p!(bin)
    script = Path.join(bin, "edw_beam")
    bat = Path.join(bin, "edw_beam.bat")
    File.write!(script, unix_stub())
    File.chmod!(script, 0o755)
    File.write!(bat, windows_stub())

    recovery = Path.join(root, "recovery.exs")

    File.write!(recovery, """
    File.write!(Path.join(Path.dirname(__ENV__.file), "recovered"), "ok\\n")
    """)

    if always_fail?, do: File.write!(Path.join(root, "always_fail"), "1\n")
    if stay_up?, do: File.write!(Path.join(root, "stay_up"), "1\n")

    ini = Path.join(root, "DesktopWebView.ini")

    extra_lifetime = Keyword.get(opts, :lifetime_ini, "")
    instances = Keyword.get(opts, :instances, nil)

    instances_ini =
      if instances do
        "instances = #{instances}\ninstance_id = #{Keyword.get(opts, :instance_id, "edw-restart")}\n"
      else
        ""
      end

    File.write!(ini, """
    [beam]
    path = #{root}
    app_name = edw_beam
    args = start
    working_dir = #{root}

    [lifetime]
    mode = reconnect
    restart_beam = true
    restart_backoff_ms = 50
    #{instances_ini}#{extra_lifetime}
    """)

    %{root: root, ini: ini, recovery: recovery, script: script}
  end

  @leader_exit_c """
  #include <errno.h>
  #include <pthread.h>
  #include <stdio.h>
  #include <stdlib.h>
  #include <time.h>
  #include <unistd.h>
  struct linger_args {
    int ms;
    const char* marker;
  };
  static void* linger(void* raw) {
    struct linger_args* args = (struct linger_args*)raw;
    struct timespec ts = {args->ms / 1000, (args->ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {}
    if (args->marker) {
      FILE* f = fopen(args->marker, "w");
      if (f) fclose(f);
    }
    _exit(1);
    return 0;
  }
  int main(int argc, char** argv) {
    static struct linger_args args;
    args.ms = argc > 1 ? atoi(argv[1]) : 2500;
    args.marker = argc > 2 ? argv[2] : NULL;
    pthread_t t;
    pthread_create(&t, 0, linger, &args);
    pthread_exit(0);
  }
  """

  @doc """
  Compiles a helper whose main thread exits while a worker thread keeps the
  process alive for `linger_ms`. Like a halting BEAM, `/proc/<pid>/stat` then
  shows `Z` although `waitpid` cannot reap the child yet. Right before `_exit`,
  it creates `<root>/leader_exited`. The next `start` of a restart fixture execs
  it once. Returns `:ok`, or `{:error, reason}` when no C compiler is available.
  """
  def write_leader_exit_helper!(root, linger_ms \\ 2500)
      when is_integer(linger_ms) and linger_ms >= 0 do
    with cc when is_binary(cc) <- System.find_executable("cc") do
      src = Path.join(root, "leader_exit.c")
      bin = Path.join(root, "leader_exit.bin")
      File.write!(src, @leader_exit_c)
      {_, 0} = System.cmd(cc, ["-pthread", "-o", bin, src], stderr_to_stdout: true)
      wrapper = Path.join(root, "leader_exit")

      File.write!(
        wrapper,
        "#!/bin/sh\nDIR=\"$(CDPATH= cd -- \"$(dirname \"$0\")\" && pwd)\"\nexec \"$DIR/leader_exit.bin\" #{linger_ms} \"$DIR/leader_exited\"\n"
      )

      File.chmod!(wrapper, 0o755)
      :ok
    else
      nil -> {:error, :no_cc}
    end
  end

  @doc "Direct children of `parent_pid` in zombie state (Linux `/proc`)."
  def zombie_children(parent_pid) when is_integer(parent_pid) do
    parent_pid
    |> direct_children()
    |> Enum.filter(fn pid ->
      case File.read("/proc/#{pid}/stat") do
        {:ok, stat} -> stat |> String.split(") ") |> List.last() |> String.starts_with?("Z")
        _ -> false
      end
    end)
  end

  def direct_children(parent_pid) when is_integer(parent_pid) do
    case :os.type() do
      {:win32, _} ->
        ps = """
        Get-CimInstance Win32_Process -Filter "ParentProcessId=#{parent_pid}" |
          ForEach-Object { $_.ProcessId }
        """

        {out, _} =
          System.cmd("powershell", ["-NoProfile", "-Command", ps], stderr_to_stdout: true)

        out
        |> String.split("\n", trim: true)
        |> Enum.map(&String.trim/1)
        |> Enum.reject(&(&1 == ""))

      _ ->
        # pgrep -P works on both Linux and macOS; GNU `ps --ppid` does not.
        {out, _} =
          System.cmd("pgrep", ["-P", Integer.to_string(parent_pid)], stderr_to_stdout: true)

        out
        |> String.split("\n", trim: true)
        |> Enum.map(&String.trim/1)
        |> Enum.reject(&(&1 == ""))
    end
  end

  def kill_pids!(pids) when is_list(pids) do
    case :os.type() do
      {:win32, _} ->
        for pid <- pids do
          System.cmd("taskkill", ["/F", "/T", "/PID", pid], stderr_to_stdout: true)
        end

        :ok

      _ ->
        # Kill the whole tree: stay_up stubs are `sh` with a `sleep` grandchild.
        for child <- pids do
          {grand, _} = System.cmd("pgrep", ["-P", child], stderr_to_stdout: true)

          for gpid <- String.split(grand, "\n", trim: true) do
            System.cmd("kill", ["-9", String.trim(gpid)], stderr_to_stdout: true)
          end

          System.cmd("kill", ["-9", child], stderr_to_stdout: true)
        end

        :ok
    end
  end

  def kill_direct_children!(parent_pid) when is_integer(parent_pid) do
    parent_pid
    |> direct_children()
    |> kill_pids!()
  end

  def count_lines(path) do
    case File.read(path) do
      {:ok, body} ->
        body |> String.replace("\r", "") |> String.split("\n", trim: true) |> length()

      {:error, _} ->
        0
    end
  end

  def wait_until(fun, timeout_ms \\ 15_000) do
    deadline = System.monotonic_time(:millisecond) + timeout_ms
    do_wait(fun, deadline)
  end

  defp do_wait(fun, deadline) do
    if fun.() do
      true
    else
      if System.monotonic_time(:millisecond) > deadline do
        false
      else
        Process.sleep(50)
        do_wait(fun, deadline)
      end
    end
  end

  defp unix_stub do
    """
    #!/bin/sh
    ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
    CMD="${1:-}"
    shift || true
    case "$CMD" in
      start)
        echo start >> "$ROOT/starts.log"
        if [ -x "$ROOT/leader_exit" ] && [ ! -f "$ROOT/leader_exit_used" ]; then
          touch "$ROOT/leader_exit_used"
          exec "$ROOT/leader_exit"
        fi
        if [ -f "$ROOT/always_fail" ]; then
          exit 1
        fi
        if [ -f "$ROOT/stay_up" ] || [ -f "$ROOT/recovered" ]; then
          while true; do sleep 3600; done
        fi
        exit 1
        ;;
      eval)
        echo "eval $*" >> "$ROOT/eval.log"
        elixir -e "$*"
        ;;
      *)
        echo "unknown command: $CMD" >&2
        exit 1
        ;;
    esac
    """
  end

  defp windows_stub do
    """
    @echo off
    set ROOT=%~dp0..
    echo cmd %*>> "%ROOT%\\calls.log"
    if /I "%~1"=="eval" (
      echo eval %~2>> "%ROOT%\\eval.log"
      elixir -e "%~2"
      exit /b %ERRORLEVEL%
    )
    echo start>> "%ROOT%\\starts.log"
    if exist "%ROOT%\\always_fail" exit /b 1
    if exist "%ROOT%\\stay_up" goto stay
    if exist "%ROOT%\\recovered" goto stay
    exit /b 1
    :stay
    ping -n 3600 127.0.0.1 >nul
    exit /b 0
    """
  end
end
