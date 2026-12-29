defmodule DesktopWebview.E2E.RestartTest do
  use ExUnit.Case, async: false

  @moduletag :e2e

  alias DesktopWebview.{BeamFixture, Binary, Launcher}

  setup do
    unless Binary.available?() do
      flunk("DesktopWebView binary missing at #{Binary.path()}")
    end

    :ok
  end

  test "runs Mix eval without start or listening" do
    root = BeamFixture.tmp_dir("edw-recover")
    on_exit(fn -> File.rm_rf(root) end)

    fx =
      BeamFixture.write_restart_fixture!(root,
        lifetime_ini: "recovery_script = #{root}/recovery.exs"
      )

    {out, status} =
      Launcher.oneshot([
        "--edw-recover",
        "--edw-config=#{fx.ini}"
      ])

    assert status == 0,
           "status=#{status} out=#{inspect(out)} calls=#{inspect(File.read(Path.join(root, "calls.log")))} eval=#{inspect(File.read(Path.join(root, "eval.log")))}"

    refute out =~ "listening "
    assert File.exists?(Path.join(root, "recovered"))
    assert BeamFixture.count_lines(Path.join(root, "starts.log")) == 0
    assert BeamFixture.count_lines(Path.join(root, "eval.log")) == 1
  end

  test "fails when recovery_script is missing" do
    {_out, status} = Launcher.oneshot(["--edw-recover"])
    assert status != 0
  end

  test "runs recovery eval after three startup crashes then start succeeds" do
    root = BeamFixture.tmp_dir("edw-restart")

    fx =
      BeamFixture.write_restart_fixture!(root,
        lifetime_ini: """
        recovery_after = 3
        recovery_script = #{root}/recovery.exs
        """
      )

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             File.exists?(Path.join(root, "recovered")) and
               BeamFixture.count_lines(Path.join(root, "starts.log")) >= 4
           end),
           "expected recovery then a successful start; starts=#{inspect(File.read(Path.join(root, "starts.log")))} eval=#{inspect(File.read(Path.join(root, "eval.log")))} calls=#{inspect(File.read(Path.join(root, "calls.log")))}"

    assert BeamFixture.count_lines(Path.join(root, "eval.log")) == 1
  end

  test "stops after three crashes when max attempts is 3 and no recovery script" do
    root = BeamFixture.tmp_dir("edw-max")
    on_exit(fn -> File.rm_rf(root) end)

    fx =
      BeamFixture.write_restart_fixture!(root,
        always_fail: true,
        lifetime_ini: """
        restart_max_attempts = 3
        """
      )

    result =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        timeout: 8_000,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    case result do
      {:error, {:exit, status, _acc}} ->
        assert status != 0

      {:ok, launcher} ->
        on_exit(fn -> stop_host(launcher) end)
        assert BeamFixture.wait_until(fn -> not host_alive?(launcher) end, 8_000)

      other ->
        flunk("unexpected launcher result: #{inspect(other)}")
    end

    assert BeamFixture.count_lines(Path.join(root, "starts.log")) == 3
    refute File.exists?(Path.join(root, "eval.log"))
  end

  test "runtime kill of BEAM child respawns start" do
    root = BeamFixture.tmp_dir("edw-runtime-kill")
    fx = BeamFixture.write_restart_fixture!(root, stay_up: true)

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    before = BeamFixture.count_lines(Path.join(root, "starts.log"))
    assert is_integer(launcher.os_pid)
    BeamFixture.kill_direct_children!(launcher.os_pid)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) > before
           end),
           "expected host to respawn BEAM after runtime kill; starts=#{inspect(File.read(Path.join(root, "starts.log")))}"

    assert host_alive?(launcher)
  end

  test "prepare_quit then BEAM exit terminates the host" do
    root = BeamFixture.tmp_dir("edw-prepare-quit")
    fx = BeamFixture.write_restart_fixture!(root, stay_up: true)

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    BeamFixture.attach_transport!(launcher.listen_port)
    child_pids = BeamFixture.direct_children(launcher.os_pid)
    assert child_pids != []
    assert {:ok, true} = DesktopWebview.Transport.call("system.prepare_quit", %{})
    before = BeamFixture.count_lines(Path.join(root, "starts.log"))
    BeamFixture.kill_pids!(child_pids)

    assert BeamFixture.wait_until(fn -> not host_alive?(launcher) end, 8_000),
           "expected host to exit after prepare_quit + BEAM death"

    assert BeamFixture.count_lines(Path.join(root, "starts.log")) == before
  end

  test "system.restart force-kills a hung BEAM tree after grace_ms and respawns immediately" do
    root = BeamFixture.tmp_dir("edw-system-restart-hung")

    fx =
      BeamFixture.write_restart_fixture!(root,
        stay_up: true,
        lifetime_ini: """
        restart_backoff_ms = 5000
        recovery_after = 1
        recovery_script = #{root}/recovery.exs
        """
      )

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    BeamFixture.attach_transport!(launcher.listen_port)
    before = BeamFixture.count_lines(Path.join(root, "starts.log"))
    t0 = System.monotonic_time(:millisecond)

    assert {:ok, true} = DesktopWebview.Transport.call("system.restart", %{"grace_ms" => 150})

    # Must force-kill the hung child after ~150 ms and respawn immediately
    # (well below the 5000 ms crash backoff) without triggering recovery.
    assert BeamFixture.wait_until(
             fn -> BeamFixture.count_lines(Path.join(root, "starts.log")) > before end,
             3_000
           ),
           "expected fast host-driven restart; starts=#{inspect(File.read(Path.join(root, "starts.log")))}"

    elapsed = System.monotonic_time(:millisecond) - t0
    assert elapsed < 3_000, "expected restart under 3000ms (no 5s backoff), got #{elapsed}ms"
    refute File.exists?(Path.join(root, "recovered"))
    assert_no_linux_zombies!(launcher)
    assert host_alive?(launcher)
  end

  test "system.restart respawns immediately when BEAM exits within grace_ms" do
    root = BeamFixture.tmp_dir("edw-system-restart-fast")

    fx =
      BeamFixture.write_restart_fixture!(root,
        stay_up: true,
        lifetime_ini: """
        restart_backoff_ms = 5000
        """
      )

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    BeamFixture.attach_transport!(launcher.listen_port)
    child_pids = BeamFixture.direct_children(launcher.os_pid)
    assert child_pids != []
    before = BeamFixture.count_lines(Path.join(root, "starts.log"))
    t0 = System.monotonic_time(:millisecond)

    assert {:ok, true} = DesktopWebview.Transport.call("system.restart", %{"grace_ms" => 3_000})
    BeamFixture.kill_pids!(child_pids)

    assert BeamFixture.wait_until(
             fn -> BeamFixture.count_lines(Path.join(root, "starts.log")) > before end,
             2_500
           ),
           "expected immediate respawn upon BEAM exit; starts=#{inspect(File.read(Path.join(root, "starts.log")))}"

    elapsed = System.monotonic_time(:millisecond) - t0
    assert elapsed < 2_500, "expected respawn well before grace_ms/backoff, got #{elapsed}ms"
    assert_no_linux_zombies!(launcher)
    assert host_alive?(launcher)
  end

  test "system.restart returns false in coupled lifetime mode" do
    root = BeamFixture.tmp_dir("edw-system-restart-coupled")

    fx =
      BeamFixture.write_restart_fixture!(root,
        stay_up: true,
        lifetime_ini: """
        mode = coupled
        """
      )

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        lifetime: :coupled,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    BeamFixture.attach_transport!(launcher.listen_port)
    before = BeamFixture.count_lines(Path.join(root, "starts.log"))

    assert {:ok, false} = DesktopWebview.Transport.call("system.restart", %{"grace_ms" => 100})
    Process.sleep(300)
    assert BeamFixture.count_lines(Path.join(root, "starts.log")) == before
    assert host_alive?(launcher)
  end

  test "system.restart with grace_ms 0 restarts cleanly once" do
    root = BeamFixture.tmp_dir("edw-system-restart-zero")

    fx =
      BeamFixture.write_restart_fixture!(root,
        stay_up: true,
        lifetime_ini: """
        restart_backoff_ms = 5000
        """
      )

    {:ok, launcher} =
      Launcher.start(
        no_beam: false,
        test_rpc: false,
        extra_args: ["--edw-config=#{fx.ini}"]
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
      File.rm_rf(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end)

    BeamFixture.attach_transport!(launcher.listen_port)
    before = BeamFixture.count_lines(Path.join(root, "starts.log"))
    t0 = System.monotonic_time(:millisecond)

    assert {:ok, true} = DesktopWebview.Transport.call("system.restart", %{"grace_ms" => 0})

    assert BeamFixture.wait_until(
             fn -> BeamFixture.count_lines(Path.join(root, "starts.log")) > before end,
             3_000
           ),
           "expected immediate force-restart; starts=#{inspect(File.read(Path.join(root, "starts.log")))}"

    elapsed = System.monotonic_time(:millisecond) - t0
    assert elapsed < 3_000, "expected restart under 3000ms, got #{elapsed}ms"
    Process.sleep(400)
    assert BeamFixture.count_lines(Path.join(root, "starts.log")) == before + 1
    assert_no_linux_zombies!(launcher)
    assert host_alive?(launcher)
  end

  if match?({:unix, :linux}, :os.type()) do
    test "BEAM whose main thread exits first is reaped, not leaked as a zombie" do
      root = BeamFixture.tmp_dir("edw-leader-zombie")
      fx = BeamFixture.write_restart_fixture!(root, stay_up: true)

      if BeamFixture.write_leader_exit_helper!(root, 2_500) != :ok do
        flunk("cc is required to build the leader-exit helper")
      end

      {:ok, launcher} =
        Launcher.start(
          no_beam: false,
          test_rpc: false,
          extra_args: ["--edw-config=#{fx.ini}"]
        )

      on_exit(fn ->
        stop_host(launcher)
        kill_fixture_children(root)
        File.rm_rf(root)
      end)

      assert BeamFixture.wait_until(fn -> File.exists?(Path.join(root, "leader_exit_used")) end)

      # A halting BEAM shows `Z` in /proc while its other threads still run, so
      # waitpid cannot reap it yet. The host must keep watching it instead of
      # spawning a replacement and dropping the child watch.
      assert BeamFixture.wait_until(
               fn -> BeamFixture.count_lines(Path.join(root, "starts.log")) >= 2 end,
               8_000
             )

      exited_before_respawn? = File.exists?(Path.join(root, "leader_exited"))

      assert BeamFixture.wait_until(
               fn -> File.exists?(Path.join(root, "leader_exited")) end,
               5_000
             )

      Process.sleep(200)

      assert_no_linux_zombies!(launcher)

      assert exited_before_respawn?,
             "host respawned while the old BEAM worker thread was still running"

      assert BeamFixture.count_lines(Path.join(root, "starts.log")) == 2
      assert host_alive?(launcher)
    end

    test "system.restart with leader-exits-first BEAM within grace_ms reaps without zombie" do
      root = BeamFixture.tmp_dir("edw-system-restart-leader-zombie")

      fx =
        BeamFixture.write_restart_fixture!(root,
          stay_up: true,
          lifetime_ini: """
          restart_backoff_ms = 5000
          """
        )

      if BeamFixture.write_leader_exit_helper!(root, 3_500) != :ok do
        flunk("cc is required to build the leader-exit helper")
      end

      {:ok, launcher} =
        Launcher.start(
          no_beam: false,
          test_rpc: false,
          extra_args: ["--edw-config=#{fx.ini}"]
        )

      on_exit(fn ->
        stop_host(launcher)
        kill_fixture_children(root)
        File.rm_rf(root)
      end)

      BeamFixture.attach_transport!(launcher.listen_port)
      assert BeamFixture.wait_until(fn -> File.exists?(Path.join(root, "leader_exit_used")) end)

      assert {:ok, true} = DesktopWebview.Transport.call("system.restart", %{"grace_ms" => 5_000})

      assert BeamFixture.wait_until(
               fn -> BeamFixture.count_lines(Path.join(root, "starts.log")) >= 2 end,
               8_000
             )

      exited_before_respawn? = File.exists?(Path.join(root, "leader_exited"))

      assert BeamFixture.wait_until(
               fn -> File.exists?(Path.join(root, "leader_exited")) end,
               5_000
             )

      Process.sleep(200)

      assert_no_linux_zombies!(launcher)

      assert exited_before_respawn?,
             "host respawned while the old BEAM worker thread was still running"

      assert BeamFixture.count_lines(Path.join(root, "starts.log")) == 2
      assert host_alive?(launcher)
    end
  end

  test "launches beam and runs recovery from a non-ASCII directory" do
    root = BeamFixture.tmp_dir("edw-unicode-joão")
    on_exit(fn -> File.rm_rf(root) end)

    src_bin = Binary.path()
    copied_bin = Path.join(root, Path.basename(src_bin))
    File.cp!(src_bin, copied_bin)

    unless match?({:win32, _}, :os.type()) do
      File.chmod!(copied_bin, 0o755)
    end

    _fx =
      BeamFixture.write_restart_fixture!(root,
        stay_up: true,
        lifetime_ini: "recovery_script = #{root}/recovery.exs"
      )

    # Auto-discover DesktopWebView.ini beside the copied host without --edw-config
    {out, status} = Launcher.oneshot(["--edw-recover"], binary: copied_bin)

    assert status == 0,
           "status=#{status} out=#{inspect(out)} calls=#{inspect(File.read(Path.join(root, "calls.log")))} eval=#{inspect(File.read(Path.join(root, "eval.log")))}"

    assert File.exists?(Path.join(root, "recovered"))
    assert BeamFixture.count_lines(Path.join(root, "eval.log")) == 1

    {:ok, launcher} =
      Launcher.start(
        binary: copied_bin,
        no_beam: false,
        test_rpc: false
      )

    on_exit(fn ->
      stop_host(launcher)
      kill_fixture_children(root)
    end)

    assert BeamFixture.wait_until(fn ->
             BeamFixture.count_lines(Path.join(root, "starts.log")) >= 1
           end),
           "expected beam start from non-ASCII dir; starts=#{inspect(File.read(Path.join(root, "starts.log")))}"
  end

  defp assert_no_linux_zombies!(%{os_pid: os_pid}) when is_integer(os_pid) do
    if match?({:unix, :linux}, :os.type()) do
      assert BeamFixture.zombie_children(os_pid) == [],
             "host leaked a zombie BEAM child"
    end
  end

  defp host_alive?(%{os_pid: os_pid}) when is_integer(os_pid) do
    case :os.type() do
      {:win32, _} ->
        {out, _} =
          System.cmd(
            "tasklist",
            ["/FI", "PID eq #{os_pid}", "/NH"],
            stderr_to_stdout: true
          )

        String.contains?(out, Integer.to_string(os_pid))

      _ ->
        {_out, status} =
          System.cmd("kill", ["-0", Integer.to_string(os_pid)], stderr_to_stdout: true)

        status == 0
    end
  end

  defp host_alive?(%{port: port}) do
    match?([_ | _], Port.info(port))
  end

  defp stop_host(%{os_pid: os_pid} = launcher) when is_integer(os_pid) do
    Launcher.stop(launcher)

    case :os.type() do
      {:win32, _} ->
        System.cmd("taskkill", ["/F", "/PID", Integer.to_string(os_pid)], stderr_to_stdout: true)

      _ ->
        System.cmd("kill", ["-9", Integer.to_string(os_pid)], stderr_to_stdout: true)
    end
  end

  defp stop_host(launcher), do: Launcher.stop(launcher)

  defp kill_fixture_children(root) do
    case :os.type() do
      {:win32, _} ->
        :ok

      _ ->
        System.cmd("pkill", ["-f", root], stderr_to_stdout: true)
    end
  end
end
