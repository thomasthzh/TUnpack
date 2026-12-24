/* TUnpack Magic-Bytes X-Ray & SmartCrack Simulator — Pure Local Demo */
(() => {
  const buttons = [...document.querySelectorAll("[data-xray-id]")];
  const fileEl = document.getElementById("xray-filename");
  const badgeEl = document.getElementById("xray-badge");
  const hexEl = document.getElementById("xray-hex-pre");
  const formatEl = document.getElementById("xray-format");
  const splitEl = document.getElementById("xray-split");
  const passEl = document.getElementById("xray-pass");
  const actionEl = document.getElementById("xray-action");
  const runBtn = document.getElementById("xray-run-btn");
  const recycleChk = document.getElementById("xray-recycle-chk");
  const logEl = document.getElementById("xray-log");
  if (!buttons.length || !hexEl || !runBtn || !logEl) return;

  const SAMPLES = {
    mp4: {
      name: "travel_vlog_2026.mp4",
      badge: "伪装后缀已识破",
      hex: [
        "00000000  50 4B 03 04 2D 00 09 00  08 00 41 7E 99 5D 00 00  |PK..-.....A~.]..|",
        "00000010  00 00 FF FF FF FF FF FF  FF FF 12 00 14 00 73 65  |..............se|",
        "00000020  63 72 65 74 5F 70 61 63  6B 2F 70 61 72 74 30 31  |cret_pack/part01|",
      ].join("\n"),
      format: "ZIP64 (PK\\x03\\x04 · 偏移 0x00)",
      split: "跨目录匹配 3 卷（含重试副本自动去重）",
      pass: "AES-256 · PBKDF2 预计算命中候选 #4",
      action: "智能单根展开 → 不嵌套多余目录",
      trace: [
        "[magic]   跳过扩展名 .mp4，实测头部 50 4B 03 04 -> ZIP64",
        "[volume]  跨目录配对 part1 / part2 / part3（已忽略重复 (1) 副本）",
        "[crack]   预计算 PBKDF2 160x 探测密码本 -> 3.4 ms 命中演示候选",
        "[extract] 4 线程双层并行展开完成，输出 1 个整洁目录",
      ],
    },
    z7: {
      name: "backup_bundle.dat.001",
      badge: "7z 分卷归组",
      hex: [
        "00000000  37 7A BC AF 27 1C 00 04  92 8A 55 12 40 00 00 00  |7z..'.....U.@...|",
        "00000010  00 00 00 00 22 00 00 00  00 00 00 00 F3 C1 4B 08  |....\".........K.|",
        "00000020  17 06 F0 03 01 09 80 30  00 07 0B 01 00 01 23 03  |.......0......#.|",
      ].join("\n"),
      format: "7-Zip (37 7A BC AF 27 1C)",
      split: "检测到 .001 → .004 共 4 卷完整",
      pass: "Header 已加密 · 优先验证密码本",
      action: "校验尾卷后并行展开",
      trace: [
        "[magic]   实测头部 37 7A BC AF 27 1C -> 7z 分卷流",
        "[volume]  自动归组 .001..004，缺失检查 0 缺口",
        "[crack]   密码本第 2 条匹配成功（演示模拟）",
        "[extract] 校验 CRC32 通过，输出目录已归位",
      ],
    },
    rar: {
      name: "lecture_slides.png",
      badge: "RAR5 伪装图",
      hex: [
        "00000000  52 61 72 21 1A 07 01 00  A1 B2 C3 D4 0D 01 05 07  |Rar!............|",
        "00000010  00 06 01 01 80 80 00 3F  1A 2B 3C 4D 02 03 0B 80  |.......?.+<M....|",
        "00000020  00 04 80 00 10 20 00 00  73 6C 69 64 65 73 2E 70  |..... ..slides.p|",
      ].join("\n"),
      format: "RAR5 (52 61 72 21 1A 07 01 00)",
      split: "单卷包（未检测到缺失分卷）",
      pass: "无密码 · 直接进入并行流",
      action: "展开至原包旁新建目录",
      trace: [
        "[magic]   非 PNG 魔数 89 50 4E 47，实测 52 61 72 21 -> RAR5",
        "[volume]  单卷完整，无需跨目录搜卷",
        "[extract] 无加密，跳过 SmartCrack 直接解压",
        "[guard]   如存在同名输出目录，自动追加序号不覆盖",
      ],
    },
  };

  let currentId = "mp4";
  function renderSample(id) {
    const s = SAMPLES[id];
    if (!s) return;
    currentId = id;
    buttons.forEach((b) => b.classList.toggle("is-active", b.dataset.xrayId === id));
    fileEl.textContent = s.name;
    badgeEl.textContent = s.badge;
    hexEl.textContent = s.hex;
    formatEl.textContent = s.format;
    splitEl.textContent = s.split;
    passEl.textContent = s.pass;
    actionEl.textContent = s.action;
    logEl.textContent = "点击「运行模拟探测」查看魔数识别、分卷配对与善后策略。";
  }

  buttons.forEach((b) => {
    b.addEventListener("click", () => renderSample(b.dataset.xrayId));
  });

  runBtn.addEventListener("click", () => {
    const s = SAMPLES[currentId];
    const recycleLine = recycleChk.checked
      ? "[cleanup] 全部嵌套成功后将原包移入回收站（失败则严格保留原包）"
      : "[cleanup] 已关闭自动回收：原包与输出目录均保留在原地";
    logEl.textContent = s.trace.concat([recycleLine]).join("\n");
  });

  renderSample("mp4");
})();
