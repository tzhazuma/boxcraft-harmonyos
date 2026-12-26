import bq from 'libboxcraft_qemu.so';
import common from '@ohos.app.ability.common';
import { fileIo as fs } from '@kit.CoreFileKit';

interface VersionInfo {
  ok: boolean;
  bridge: string;
  version: string;
  upstream_tag: string;
  upstream_commit: string;
  crates: string[];
}

interface LoaderInfo {
  dir: string;
  slirp_loaded: boolean;
  slirp_error: string;
  qemu_loaded: boolean;
  qemu_lib: string;
  qemu_error: string;
  system_entry: boolean;
  img_loaded: boolean;
  img_error: string;
  img_entry: boolean;
}

interface VmStatus {
  started: boolean;
  running: boolean;
  exit_code: number;
  serial_bytes: number;
  serial_connected: boolean;
}

interface InitResp {
  ok: boolean;
  error: string;
  files_dir: string;
  bridge: VersionInfo;
  loader: LoaderInfo;
}

interface BridgeStatusResp {
  ok: boolean;
  loader: LoaderInfo;
  vm: VmStatus;
}

interface DerivedInfo {
  architecture_label: string;
  cpu_model_label: string;
  network_label: string;
  firmware_label: string;
  guest_reset_label: string;
}

interface ModelResp {
  ok: boolean;
  valid: boolean;
  error: string;
  firmware_ok: boolean;
  firmware_error: string;
  derived: DerivedInfo;
}

interface ValidateResp {
  ok: boolean;
  error: string;
  summary: string;
  model: ModelResp;
}

interface SpecReq {
  name: string;
  cpus: number;
  memory_mb: number;
  disk_mb: number;
}

interface VmSpec {
  name: string;
  cpus: number;
  memory_mb: number;
  disk_mb: number;
  kernel: string;
  initrd: string;
  disk_path: string;
  bios_dir: string;
  append: string;
  network: boolean;
}

interface StartModel {
  summary: string;
}

interface StartResp {
  ok: boolean;
  stage: string;
  error: string;
  already_started: boolean;
  running: boolean;
  exit_code: number;
  state: string;
  argv: string[];
  model: StartModel;
  loader: LoaderInfo;
  serial_socket: string;
  qmp_socket: string;
}

interface DiskReq {
  path: string;
  size_mb: number;
}

interface DiskResp {
  ok: boolean;
  error: string;
  existing: boolean;
  exit_code: number;
  signal: number;
  path: string;
  size_bytes: number;
  format: string;
  output: string;
}

interface WriteResp {
  ok: boolean;
  error: string;
  written: number;
}

interface QmpResp {
  ok: boolean;
  error: string;
  execute: string;
  response: string;
}

interface StopResp {
  ok: boolean;
  error: string;
  qmp: QmpResp;
  vm: VmStatus;
}

@Entry
@Component
struct Index {
  @State versionLine: string = 'BoxCraft VM · QEMU (TCI) on HarmonyOS';
  @State modelSummary: string = '尚未验证：点击「验证 VM 规格」由上游 boxcraft-model 校验';
  @State diskSummary: string = '磁盘：未创建（可选，用于持久化）';
  @State statusLine: string = '初始化中…';
  @State serialText: string = '';
  @State running: boolean = false;
  @State started: boolean = false;
  @State cpus: number = 2;
  @State memoryMb: number = 256;
  @State diskMb: number = 64;
  @State cmdInput: string = '';
  @State bytesRead: number = 0;

  private filesDir: string = '';
  private kernelPath: string = '';
  private initrdPath: string = '';
  private diskPath: string = '';
  private diskReady: boolean = false;
  private timerId: number = -1;
  private tick: number = 0;
  private scroller: Scroller = new Scroller();

  aboutToAppear(): void {
    try {
      const ctx = getContext(this) as common.UIAbilityContext;
      this.filesDir = ctx.filesDir;
    } catch (e) {
      this.filesDir = '';
    }
    this.diskPath = this.filesDir + '/vm/disk.qcow2';
    this.refreshBridge();
  }

  aboutToDisappear(): void {
    this.stopTimer();
  }

  private stopTimer(): void {
    if (this.timerId >= 0) {
      clearInterval(this.timerId);
      this.timerId = -1;
    }
  }

  private refreshBridge(): void {
    if (this.filesDir.length === 0) {
      this.statusLine = '无法获取应用 filesDir';
      return;
    }
    try {
      const r = JSON.parse(bq.initBridge(this.filesDir)) as InitResp;
      if (!r.ok) {
        this.statusLine = 'bridge 初始化失败: ' + r.error;
        return;
      }
      const v = r.bridge;
      this.versionLine = `BoxCraft model ${v.version} (${v.upstream_tag} @ ${v.upstream_commit.substring(0, 10)}) · QEMU ${r.loader.qemu_lib}`;
      const ld = r.loader;
      const qemuState = ld.system_entry ? `QEMU 已加载 (${ld.qemu_lib}, qemu_system_entry ✓)` : `QEMU 未加载: ${ld.qemu_error}`;
      const slirpState = ld.slirp_loaded ? 'libslirp ✓' : `libslirp ✗ ${ld.slirp_error}`;
      const imgState = ld.img_entry ? 'libqemu-img ✓' : `libqemu-img ✗ ${ld.img_error}`;
      this.statusLine = `dlopen: ${qemuState} · ${slirpState} · ${imgState}`;
    } catch (e) {
      this.statusLine = 'initBridge 调用异常';
    }
  }

  private extractRaw(rawPath: string, destPath: string): boolean {
    try {
      if (this.fileExists(destPath)) {
        return true;
      }
    } catch (e) {
      // not extracted yet
    }
    try {
      const ctx = getContext(this) as common.UIAbilityContext;
      const rm = ctx.resourceManager;
      const data: Uint8Array = rm.getRawFileContentSync(rawPath);
      const file = fs.openSync(destPath, fs.OpenMode.CREATE | fs.OpenMode.READ_WRITE | fs.OpenMode.TRUNC);
      try {
        const chunk: number = 1024 * 1024;
        let off: number = 0;
        while (off < data.length) {
          const end: number = Math.min(off + chunk, data.length);
          const part: Uint8Array = data.slice(off, end);
          fs.writeSync(file.fd, part.buffer);
          off = end;
        }
      } finally {
        fs.closeSync(file);
      }
      return fs.accessSync(destPath);
    } catch (e) {
      this.statusLine = 'rawfile 解包失败: ' + rawPath;
      return false;
    }
  }

  private prepareGuest(): boolean {
    const vmDir = this.filesDir + '/vm';
    const qemuDir = this.filesDir + '/qemu';
    try {
      if (!fs.accessSync(vmDir)) {
        fs.mkdirSync(vmDir);
      }
    } catch (e) {
      this.statusLine = '创建 vm 目录失败';
      return false;
    }
    try {
      if (!fs.accessSync(qemuDir)) {
        fs.mkdirSync(qemuDir);
      }
    } catch (e) {
      // optional firmware/keymap directory
    }
    this.kernelPath = vmDir + '/kernel_aarch64';
    this.initrdPath = vmDir + '/initramfs.cpio.gz';
    this.statusLine = '正在从 rawfile 解包 Alpine 内核与 initramfs…';
    if (!this.extractRaw('vm/kernel_aarch64', this.kernelPath)) {
      return false;
    }
    if (!this.extractRaw('vm/initramfs.cpio.gz', this.initrdPath)) {
      return false;
    }
    this.extractRaw('qemu/efi-virtio.rom', qemuDir + '/efi-virtio.rom');
    return true;
  }

  private fileExists(p: string): boolean {
    try {
      return fs.accessSync(p);
    } catch (e) {
      return false;
    }
  }

  private specReq(): SpecReq {
    const req: SpecReq = {
      name: 'BoxCraft VM',
      cpus: Math.round(this.cpus),
      memory_mb: Math.round(this.memoryMb),
      disk_mb: Math.round(this.diskMb),
    };
    return req;
  }

  private validateSpec(): void {
    try {
      const r = JSON.parse(bq.validateVm(JSON.stringify(this.specReq()))) as ValidateResp;
      if (!r.ok) {
        this.modelSummary = '校验调用失败: ' + r.error;
        return;
      }
      const m = r.model;
      const d = m.derived;
      const verdict = m.valid && m.firmware_ok ? 'VALID' : 'INVALID';
      let line = `boxcraft-model → ${verdict} | ${r.summary}`;
      if (m.error.length > 0) {
        line += ` | validate: ${m.error}`;
      }
      if (m.firmware_error.length > 0) {
        line += ` | firmware: ${m.firmware_error}`;
      }
      line += `\narch=${d.architecture_label} · cpu=${d.cpu_model_label} · net=${d.network_label} · firmware=${d.firmware_label} · reset=${d.guest_reset_label}`;
      this.modelSummary = line;
      this.statusLine = m.valid && m.firmware_ok ? 'BoxCraft 模型校验通过' : 'BoxCraft 模型校验未通过';
    } catch (e) {
      this.modelSummary = 'validateVm 调用异常';
    }
  }

  private makeDisk(): void {
    if (this.filesDir.length === 0) {
      return;
    }
    const vmDir = this.filesDir + '/vm';
    try {
      if (!fs.accessSync(vmDir)) {
        fs.mkdirSync(vmDir);
      }
    } catch (e) {
      this.diskSummary = '创建 vm 目录失败';
      return;
    }
    this.statusLine = 'qemu-img create -f qcow2 … (fork + libqemu-img.so)';
    try {
      const req: DiskReq = { path: this.diskPath, size_mb: Math.round(this.diskMb) };
      const r = JSON.parse(bq.createDisk(JSON.stringify(req))) as DiskResp;
      if (!r.ok) {
        this.diskSummary = `qemu-img 创建磁盘失败 (exit ${r.exit_code}): ${r.error} ${r.output}`;
        this.statusLine = 'qemu-img 失败';
        return;
      }
      this.diskReady = true;
      const mib: number = Math.round(r.size_bytes / 1024 / 1024);
      this.diskSummary = `QCOW2 磁盘就绪: ${r.path} (${mib} MiB 分配${r.existing ? '，已存在' : '，新创建'})`;
      this.statusLine = 'qemu-img 创建磁盘成功';
    } catch (e) {
      this.diskSummary = 'createDisk 调用异常';
    }
  }

  private startVm(): void {
    if (this.running) {
      this.statusLine = '虚拟机已在运行';
      return;
    }
    if (this.started) {
      this.statusLine = 'QEMU 单实例限制：虚拟机已在本进程运行过；完全关闭并重新打开应用后可再次启动';
      return;
    }
    if (!this.prepareGuest()) {
      return;
    }
    const spec: VmSpec = {
      name: 'BoxCraft VM',
      cpus: Math.round(this.cpus),
      memory_mb: Math.round(this.memoryMb),
      disk_mb: Math.round(this.diskMb),
      kernel: this.kernelPath,
      initrd: this.initrdPath,
      disk_path: this.fileExists(this.diskPath) ? this.diskPath : '',
      bios_dir: this.filesDir + '/qemu',
      append: 'console=ttyAMA0 rdinit=/init panic=-1 loglevel=4',
      network: true,
    };
    this.serialText = '';
    this.bytesRead = 0;
    this.statusLine = '正在启动 QEMU (TCI)… 首次 boot 可能需要数十秒到数分钟';
    try {
      const r = JSON.parse(bq.startVm(JSON.stringify(spec))) as StartResp;
      if (!r.ok) {
        if (r.already_started) {
          this.started = true;
          this.running = r.running;
        }
        const stage: string = r.stage.length > 0 ? r.stage : 'startVm';
        this.statusLine = `启动失败 [${stage}]: ${r.error}`;
        this.serialText += `\n[BoxCraft] 启动失败 [${stage}]: ${r.error}\n`;
        return;
      }
      this.started = true;
      this.running = true;
      let argsText: string = '';
      for (let i = 0; i < r.argv.length; i++) {
        argsText += (i > 0 ? ' ' : '') + r.argv[i];
      }
      this.serialText = `[BoxCraft] qemu_system_entry argv:\n${argsText}\n[BoxCraft] ${r.model.summary}\n[BoxCraft] 等待串口输出…\n`;
      this.statusLine = `QEMU 运行中 · ${r.model.summary}`;
      this.stopTimer();
      this.tick = 0;
      this.timerId = setInterval(() => {
        this.pollVm();
      }, 250);
    } catch (e) {
      this.statusLine = 'startVm 调用异常';
    }
  }

  private appendSerial(chunk: string): void {
    this.serialText += chunk;
    if (this.serialText.length > 60000) {
      this.serialText = this.serialText.substring(this.serialText.length - 50000);
    }
  }

  private scrollBottom(): void {
    try {
      this.scroller.scrollEdge(Edge.Bottom);
    } catch (e) {
      // ignore scroll errors
    }
  }

  private pollVm(): void {
    try {
      const chunk: string = bq.readSerial();
      if (chunk.length > 0) {
        this.appendSerial(chunk);
        this.bytesRead += chunk.length;
        this.scrollBottom();
      }
      this.tick++;
      if (this.tick % 4 === 0) {
        const st = JSON.parse(bq.bridgeStatus()) as BridgeStatusResp;
        if (st.ok) {
          this.running = st.vm.running;
          if (!st.vm.running) {
            this.stopTimer();
            this.appendSerial(`\n[BoxCraft] QEMU 已退出，退出码 ${st.vm.exit_code}（串口 ${st.vm.serial_bytes} 字节）\n`);
            this.statusLine = `虚拟机已退出 · exit code ${st.vm.exit_code} · 请重启应用后再启动新的虚拟机`;
            this.scrollBottom();
            return;
          }
          this.statusLine = `QEMU 运行中 · 串口 ${st.vm.serial_bytes} 字节 · serial ${st.vm.serial_connected ? '已连接' : '连接中…'}`;
        }
      }
    } catch (e) {
      this.statusLine = 'pollVm 调用异常';
    }
  }

  private sendCommand(): void {
    const cmd: string = this.cmdInput.trim();
    if (cmd.length === 0) {
      return;
    }
    try {
      const r = JSON.parse(bq.writeSerial(cmd + '\n')) as WriteResp;
      if (!r.ok) {
        this.statusLine = '发送失败: ' + r.error;
        return;
      }
      this.cmdInput = '';
      this.statusLine = `已发送 ${r.written} 字节到串口`;
    } catch (e) {
      this.statusLine = 'writeSerial 调用异常';
    }
  }

  private sendPoweroff(): void {
    if (!this.running) {
      this.statusLine = '虚拟机未运行';
      return;
    }
    try {
      const r = JSON.parse(bq.writeSerial('poweroff -f\n')) as WriteResp;
      this.statusLine = r.ok ? '已向 guest 发送 poweroff -f' : 'poweroff 发送失败: ' + r.error;
    } catch (e) {
      this.statusLine = 'poweroff 调用异常';
    }
  }

  private stopVm(): void {
    if (!this.running) {
      this.statusLine = '虚拟机未运行';
      return;
    }
    this.statusLine = '正在通过 QMP 发送 quit…';
    try {
      const r = JSON.parse(bq.stopVm()) as StopResp;
      if (!r.ok) {
        this.statusLine = 'QMP 关机失败: ' + r.error + '（可在终端输入 poweroff -f）';
        return;
      }
      this.statusLine = `QMP quit 已发送: ${r.qmp.response} · 等待 QEMU 退出…`;
    } catch (e) {
      this.statusLine = 'stopVm 调用异常';
    }
  }

  private sendMonitorQuery(): void {
    if (!this.running) {
      this.statusLine = '虚拟机未运行';
      return;
    }
    try {
      const r = JSON.parse(bq.sendMonitor('status')) as QmpResp;
      if (!r.ok) {
        this.statusLine = 'QMP 查询失败: ' + r.error;
        return;
      }
      this.statusLine = `QMP ${r.execute}: ${r.response}`;
    } catch (e) {
      this.statusLine = 'sendMonitor 调用异常';
    }
  }

  build() {
    Column({ space: 6 }) {
      Text('BoxCraft · QEMU 虚拟机')
        .fontSize(22)
        .fontWeight(FontWeight.Bold)
        .width('100%')
      Text(this.versionLine)
        .fontSize(10)
        .fontColor('#475569')
        .width('100%')

      // VM configuration card
      Column({ space: 4 }) {
        Row({ space: 6 }) {
          Text(`vCPU ${Math.round(this.cpus)}`)
            .fontSize(12)
            .width(92)
          Slider({ value: this.cpus, min: 1, max: 4, step: 1 })
            .layoutWeight(1)
            .onChange((v: number) => {
              this.cpus = Math.round(v);
            })
        }.width('100%')

        Row({ space: 6 }) {
          Text(`内存 ${Math.round(this.memoryMb)} MiB`)
            .fontSize(12)
            .width(112)
          Slider({ value: this.memoryMb, min: 128, max: 1024, step: 64 })
            .layoutWeight(1)
            .onChange((v: number) => {
              this.memoryMb = Math.round(v);
            })
        }.width('100%')

        Row({ space: 6 }) {
          Text('磁盘 MiB')
            .fontSize(12)
            .width(64)
          TextInput({ text: `${Math.round(this.diskMb)}` })
            .fontSize(12)
            .type(InputType.Number)
            .layoutWeight(1)
            .height(34)
            .onChange((v: string) => {
              const n: number = Number.parseInt(v);
              if (!Number.isNaN(n) && n >= 16 && n <= 4096) {
                this.diskMb = n;
              }
            })
          Text('预设: Alpine Shell (virt)')
            .fontSize(11)
            .fontColor('#0f766e')
        }.width('100%')

        Row({ space: 6 }) {
          Button('验证 VM 规格 (BoxCraft model)')
            .fontSize(12)
            .height(34)
            .layoutWeight(1)
            .backgroundColor('#0f766e')
            .onClick(() => {
              this.validateSpec();
            })
          Button('创建 QCOW2 (qemu-img)')
            .fontSize(12)
            .height(34)
            .layoutWeight(1)
            .backgroundColor('#1d4ed8')
            .onClick(() => {
              this.makeDisk();
            })
        }.width('100%')
      }
      .width('100%')
      .padding(8)
      .backgroundColor('#f1f5f9')
      .borderRadius(8)

      Text(this.modelSummary)
        .fontSize(10)
        .fontColor('#334155')
        .width('100%')
      Text(this.diskSummary)
        .fontSize(10)
        .fontColor('#334155')
        .width('100%')

      Row({ space: 6 }) {
        Button(this.running ? '虚拟机运行中' : (this.started ? '已运行过 (单实例)' : '启动虚拟机 (QEMU TCI)'))
          .fontSize(13)
          .height(40)
          .layoutWeight(1)
          .enabled(!this.running && !this.started)
          .backgroundColor(this.running || this.started ? '#94a3b8' : '#16a34a')
          .onClick(() => {
            this.startVm();
          })
        Button('关机 (poweroff -f)')
          .fontSize(12)
          .height(40)
          .backgroundColor('#b45309')
          .onClick(() => {
            this.sendPoweroff();
          })
        Button('QMP quit')
          .fontSize(12)
          .height(40)
          .backgroundColor('#b91c1c')
          .onClick(() => {
            this.stopVm();
          })
      }.width('100%')

      Text(this.statusLine)
        .fontSize(11)
        .fontColor('#0f766e')
        .width('100%')
        .maxLines(3)

      // Terminal
      Scroll(this.scroller) {
        Text(this.serialText.length > 0 ? this.serialText : '(guest 串口输出将显示在这里)')
          .fontSize(11)
          .fontColor('#d1fae5')
          .width('100%')
          .padding(8)
      }
      .width('100%')
      .layoutWeight(1)
      .backgroundColor('#0b1020')
      .borderRadius(6)
      .align(Alignment.TopStart)

      Row({ space: 6 }) {
        TextInput({ text: this.cmdInput, placeholder: '输入命令，如 uname -a、ls、cat /proc/cpuinfo' })
          .fontSize(12)
          .layoutWeight(1)
          .height(38)
          .enterKeyType(EnterKeyType.Send)
          .onChange((v: string) => {
            this.cmdInput = v;
          })
          .onSubmit((enterKey: EnterKeyType) => {
            this.sendCommand();
          })
        Button('发送')
          .fontSize(12)
          .height(38)
          .backgroundColor('#2563eb')
          .onClick(() => {
            this.sendCommand();
          })
        Button('QMP')
          .fontSize(12)
          .height(38)
          .backgroundColor('#475569')
          .onClick(() => {
            this.sendMonitorQuery();
          })
      }.width('100%')

      Text('说明：QEMU 以 TCG 解释器 (TCI) 模式纯软件模拟 ARM64，不使用 KVM/JIT；手机沙箱内速度有限，首次启动到 shell 提示符可能需要数十秒到数分钟，属正常现象。每个应用进程仅支持启动一次 QEMU（全局状态不可重入），退出后请重启应用。串口已读取 ' + this.bytesRead + ' 字符。')
        .fontSize(10)
        .fontColor('#64748b')
        .width('100%')
    }
    .width('100%')
    .height('100%')
    .padding(10)
    .backgroundColor('#ffffff')
  }
}
