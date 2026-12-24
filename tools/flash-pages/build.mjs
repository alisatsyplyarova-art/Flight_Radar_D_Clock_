// Собирает docs/flash-nvsafe/index.html и docs/flash-full/index.html.
// Библиотека и служебные файлы встраиваются внутрь, страницам не нужны другие файлы.
import { readFileSync, writeFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

const here = dirname(fileURLToPath(import.meta.url));
const docs = join(here, "..", "..", "docs");
const template = readFileSync(join(here, "template.html"), "utf8").replace(/\r\n/g, "\n");

const source = readFileSync(join(here, "esptool-js-0.5.4.js"), "utf8");
const exported = source.match(/export\{([^}]*)\};?\s*$/);
if (!exported) throw new Error("Не найден export в esptool-js");
const nameOf = (n) => exported[1].match(new RegExp(`(\\w+) as ${n}(?:,|$)`))[1];
const lib = source.slice(0, exported.index) +
  `\nreturn { ESPLoader: ${nameOf("ESPLoader")}, Transport: ${nameOf("Transport")} };`;
if (/<\/script|<!--/i.test(lib)) throw new Error("Библиотеку нельзя встроить в HTML");

const service = [["bootloader.bin", 0x0], ["partitions.bin", 0x8000], ["boot_app0.bin", 0xe000]]
  .map(([name, address]) => ({ name, address, base64: readFileSync(join(docs, "flash-nvsafe", name)).toString("base64") }));

const pages = {
  "flash-nvsafe": {
    MODE: "update",
    TITLE: "обновление по USB",
    FILE_LABEL: "файл прошивки приложения (.ino.bin)",
    INTRO: `<div class="box"><p>Настройки и Wi-Fi сохраняются: записываются только загрузчик, таблица разделов, boot_app0 и приложение. Раздел NVS не стирается.</p></div>`,
    SERVICE: service
  },
  "flash-full": {
    MODE: "full",
    TITLE: "полная прошивка по USB",
    FILE_LABEL: "полный файл (.ino.merged.bin)",
    INTRO: `<div class="warn"><b>Внимание:</b> записывается вся память. Настройки и Wi-Fi будут стёрты. Перед прошивкой сохраните их через «Настройки → Экспорт», после прошивки импортируйте обратно. Для обычного обновления откройте <a href="../flash-nvsafe/">страницу с сохранением настроек</a>.</div>`,
    SERVICE: []
  }
};

for (const [dir, p] of Object.entries(pages)) {
  const html = template
    .replaceAll("{{TITLE}}", p.TITLE)
    .replace("{{MODE}}", p.MODE)
    .replace("{{FILE_LABEL}}", p.FILE_LABEL)
    .replace("{{INTRO}}", () => p.INTRO)
    .replace("/*{{SERVICE}}*/[]", () => JSON.stringify(p.SERVICE))
    .replace("/*{{LIB}}*/", () => lib);
  if (/{{[A-Z_]+}}/.test(html)) throw new Error("Остались незаполненные места: " + dir);
  writeFileSync(join(docs, dir, "index.html"), html);
  console.log(dir, html.length);
}
