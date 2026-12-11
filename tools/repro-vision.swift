// Reprodutor do hang de 05/12: só VNRecognizeDocumentsRequest (Swift: RecognizeDocumentsRequest) sobre imagens sintéticas.
// Uso: repro-vision [--seco] [--segundos N=300] [--paralelo P=1] [--saida DIR] [--help]. Para no 1o .gpuRestart novo.
// --seco: só gera as imagens (CPU), sem Vision e sem GPU de computação; também confere o formato da linha de erro de MTLCommandBuffer com um erro SINTÉTICO.
// E5 (06/12): grava MTLCommandBuffer.error (domínio, código) no handler de conclusão, com mach_absolute_time da conclusão (mesma base "mach=" das demais linhas),
// uma linha "cb-erro" por ocorrência e um "cb-resumo" no fim (commits vistos x erros: 0 commits = o Vision não passou por esta classe neste processo).
import Foundation
import Metal
import ObjectiveC
import Vision
import CoreGraphics
import CoreText
import ImageIO

let args = CommandLine.arguments
// ajuda ou argumento desconhecido NUNCA iniciam carga (05/12: --help rodou 300 s)
let uso = "uso: repro-vision [--seco] [--segundos N=300] [--paralelo P=1] [--saida DIR] [--help]"
do {
    var i = 1
    while i < args.count {
        if args[i] == "--seco" { i += 1 }
        else if ["--segundos", "--paralelo", "--saida"].contains(args[i]), i + 1 < args.count, args[i] == "--saida" ? !args[i + 1].hasPrefix("-") : Int(args[i + 1]) != nil { i += 2 }
        else if args[i] == "--help" || args[i] == "-h" { print(uso); exit(0) }
        else { print("argumento invalido: \(args[i])\n\(uso)"); exit(2) }
    }
}
func opt(_ n: String, _ d: String) -> String { if let i = args.firstIndex(of: n), i + 1 < args.count { return args[i + 1] }; return d }
let seco = args.contains("--seco")
let segundos = Double(opt("--segundos", "300")) ?? 300
let paralelo = max(1, min(8, Int(opt("--paralelo", "1")) ?? 1))
let saida = opt("--saida", "/Users/Shared/g15-teste/repro-vision")
try? FileManager.default.createDirectory(atPath: saida, withIntermediateDirectories: true)
let logPath = saida + "/repro-\(Int(Date().timeIntervalSince1970)).log"
FileManager.default.createFile(atPath: logPath, contents: nil)
let logFile = FileHandle(forWritingAtPath: logPath)!
let trava = NSLock()
func log(_ s: String) {
    trava.lock(); defer { trava.unlock() }
    let l = ISO8601DateFormatter().string(from: Date()) + " " + s + "\n"
    // UM write() atomico por linha no arquivo e no stdout (sem print bufferizado: nada intercala com outra linha nem com stderr sem buffer)
    let b = Array(l.utf8)
    _ = b.withUnsafeBytes { write(logFile.fileDescriptor, $0.baseAddress, $0.count) }
    fcntl(logFile.fileDescriptor, F_FULLFSYNC)
    _ = b.withUnsafeBytes { write(1, $0.baseAddress, $0.count) }
}
// documento falso: título, parágrafos e uma tabela, tudo gerado aqui (nenhum arquivo do usuário)
func imagem(_ semente: Int, _ w: Int, _ h: Int) -> CGImage {
    let c = CGContext(data: nil, width: w, height: h, bitsPerComponent: 8, bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(), bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue)!
    c.setFillColor(CGColor(red: 1, green: 1, blue: 1, alpha: 1)); c.fill(CGRect(x: 0, y: 0, width: w, height: h))
    func texto(_ s: String, _ x: Int, _ y: Int, _ t: CGFloat) {
        let a = [kCTFontAttributeName: CTFontCreateWithName("Helvetica" as CFString, t, nil)] as CFDictionary
        c.textPosition = CGPoint(x: x, y: y); CTLineDraw(CTLineCreateWithAttributedString(CFAttributedStringCreate(nil, s as CFString, a)!), c)
    }
    texto("Relatorio sintetico \(semente)", 60, h - 80, 44)
    for i in 0..<18 { texto("Linha \(i): valor \((semente * 31 + i * 17) % 9973) referencia ABC-\(i) texto de preenchimento para o reconhecimento", 60, h - 140 - i * 34, 22) }
    c.setStrokeColor(CGColor(red: 0, green: 0, blue: 0, alpha: 1)); c.setLineWidth(2)
    for l in 0..<8 { for k in 0..<4 { let r = CGRect(x: 60 + k * (w - 120) / 4, y: 60 + l * 44, width: (w - 120) / 4, height: 44); c.stroke(r); texto("C\(l)-\(k) \(semente % 100)", Int(r.minX) + 10, Int(r.minY) + 14, 20) } }
    return c.makeImage()!
}
let diag = "/Library/Logs/DiagnosticReports"
let antes = Set((try? FileManager.default.contentsOfDirectory(atPath: diag)) ?? [])
func novoHang() -> String? { ((try? FileManager.default.contentsOfDirectory(atPath: diag)) ?? []).first { $0.hasSuffix(".gpuRestart") && !antes.contains($0) } }
let tamanhos: [(Int, Int)] = {   // REPRO_TAM="900x1200,600x800" substitui a lista (so para variar a taxa de eventos)
    guard let e = ProcessInfo.processInfo.environment["REPRO_TAM"] else { return [(1200, 1600), (2000, 2600), (900, 1200), (3000, 4000)] }
    let l = e.split(separator: ",").compactMap { t -> (Int, Int)? in let p = t.split(separator: "x").compactMap { Int($0) }; return p.count == 2 ? (p[0], p[1]) : nil }
    return l.isEmpty ? [(1200, 1600)] : l }()
// ---- E5: erros de MTLCommandBuffer ----
let travaCB = NSLock()
var cbCommits = 0, cbErros = 0
func linhaErroCB(_ mach: UInt64, _ rotulo: String, _ fila: String, _ status: Int, _ erro: NSError?, _ id: UInt, _ tidx: UInt64) -> String {
    var enc = ""
    if let infos = erro?.userInfo["MTLCommandBufferEncoderInfoErrorKey"] as? [MTLCommandBufferEncoderInfo] { enc = infos.map { "\($0.label)/\($0.errorState.rawValue)" }.joined(separator: ",") }
    let desc = (erro?.localizedDescription ?? "sem-NSError").replacingOccurrences(of: "\n", with: " ").replacingOccurrences(of: "\r", with: " ")
    return "cb-erro mach=\(mach) status=\(status) dominio=\(erro?.domain ?? "sem-erro") codigo=\(erro.map { String($0.code) } ?? "sem-erro") cb=0x\(String(id, radix: 16)) rotulo=\(rotulo) fila=\(fila) tid=\(tidx) encoders=\(enc) desc=\(desc)"
}
func registraErroCB(_ mach: UInt64, _ rotulo: String, _ fila: String, _ status: Int, _ erro: NSError?, _ id: UInt) {
    travaCB.lock(); cbErros += 1; travaCB.unlock()
    log(linhaErroCB(mach, rotulo, fila, status, erro, id, tid()))
}
func resumoCB() { travaCB.lock(); let c = cbCommits, e = cbErros; travaCB.unlock(); log("cb-resumo commits=\(c) erros=\(e) mach=\(mach_absolute_time())") }
typealias CommitFn = @convention(c) (AnyObject, Selector) -> Void
var cbGanchados = Set<String>()
// troca o -commit da classe concreta do command buffer por um que acrescenta um completed handler ANTES de comitar (so se ainda nao comitado)
func ganchoCommit(_ cls: AnyClass) -> String {
    let nome = NSStringFromClass(cls)
    if cbGanchados.contains(nome) { return "ja" }
    let sel = NSSelectorFromString("commit")
    guard let m = class_getInstanceMethod(cls, sel) else { return "sem-commit" }
    let orig = unsafeBitCast(method_getImplementation(m), to: CommitFn.self)
    let bloco: @convention(block) (AnyObject) -> Void = { obj in
        if let cb = obj as? MTLCommandBuffer, cb.status.rawValue <= MTLCommandBufferStatus.enqueued.rawValue {
            travaCB.lock(); cbCommits += 1; travaCB.unlock()
            let rotulo = cb.label ?? "", fila = cb.commandQueue.label ?? "", id = UInt(bitPattern: Unmanaged.passUnretained(cb).toOpaque())
            cb.addCompletedHandler { b in
                let mach = mach_absolute_time()          // primeira coisa do handler: mesma base "mach=" das linhas do log
                if b.status == .error || b.error != nil { registraErroCB(mach, rotulo, fila, Int(b.status.rawValue), b.error as NSError?, id) }
            }
        }
        orig(obj, sel)
    }
    method_setImplementation(m, imp_implementationWithBlock(bloco))
    cbGanchados.insert(nome)
    return "instalado"
}
func instalaGanchosCB() {
    for d in MTLCopyAllDevices() {
        guard let q = d.makeCommandQueue() else { log("gancho cb: \(d.name) sem fila"); continue }
        var cbs: [MTLCommandBuffer] = []
        if let a = q.makeCommandBuffer() { cbs.append(a) }
        if let b = q.makeCommandBufferWithUnretainedReferences() { cbs.append(b) }
        for cb in cbs { if let c = object_getClass(cb) { log("gancho cb: dispositivo=\(d.name) classe=\(NSStringFromClass(c)) \(ganchoCommit(c))") } }   // nunca comitados
    }
}
log("inicio seco=\(seco) segundos=\(segundos) paralelo=\(paralelo)")
func tid() -> UInt64 { var t: UInt64 = 0; pthread_threadid_np(nil, &t); return t }
func saidaDe(_ cmd: String, _ a: [String]) -> String {
    let p = Process(); p.executableURL = URL(fileURLWithPath: cmd); p.arguments = a
    let o = Pipe(); p.standardOutput = o; p.standardError = FileHandle.nullDevice
    do { try p.run() } catch { return "" }
    let d = o.fileHandleForReading.readDataToEndOfFile(); p.waitUntilExit()
    return String(decoding: d, as: UTF8.self).trimmingCharacters(in: .whitespacesAndNewlines)
}
// maior ctxId do CtxMap da kext (so leitura do IORegistry), antes da carga
func maxCtxId() -> String {
    let py = """
import sys, subprocess
sys.path.insert(0, '/usr/local/libexec/xe-hang')
import g15_flight_ring as f
b = f.parse_xe_recibos(subprocess.run(['/usr/local/libexec/xe-hang/xe-recibos', '-t', '2', 'G15FlightCtxMap:0'], capture_output=True, text=True, timeout=4).stdout)
v = [x['ctxId'] for x in f.ctx_map(f.records(b['G15FlightCtxMap'])[1]).values() if isinstance(x.get('ctxId'), int)]
print(max(v) if v else 'INDISPONIVEL')
"""
    let r = saidaDe("/usr/bin/python3", ["-I", "-B", "-c", py])
    return r.isEmpty ? "INDISPONIVEL" : r
}
let carimbo = Int(Date().timeIntervalSince1970)
do {
    var tb = mach_timebase_info_data_t(); mach_timebase_info(&tb)
    var carga = [Double](repeating: 0, count: 3); getloadavg(&carga, 3)
    let ctx = seco ? "nao-lido (seco)" : maxCtxId()
    let m: [String: Any] = ["pid": getpid(), "args": args, "inicio_utc": ISO8601DateFormatter().string(from: Date()),
        "mach": mach_absolute_time(), "tb_numer": tb.numer, "tb_denom": tb.denom, "paralelo": paralelo, "segundos": segundos,
        "tamanhos": tamanhos.map { "\($0.0)x\($0.1)" }, "load": carga, "cpus": ProcessInfo.processInfo.activeProcessorCount,
        "macos": ProcessInfo.processInfo.operatingSystemVersionString, "boot_args": saidaDe("/usr/sbin/nvram", ["boot-args"]),
        "binario_shasum": saidaDe("/usr/bin/shasum", ["-a", "256", Bundle.main.executablePath ?? args[0]]),
        "outros_usuarios_gpu": saidaDe("/usr/bin/pgrep", ["-l", "AnyDesk|Google Chrome|Code Helper"]), "max_ctx_id_antes": ctx, "log": logPath]
    if let d = try? JSONSerialization.data(withJSONObject: m, options: [.prettyPrinted, .sortedKeys]) {
        for n in ["manifest-repro.json", "manifest-repro-\(carimbo).json"] {
            let u = saida + "/" + n; try? d.write(to: URL(fileURLWithPath: u))
            if let h = FileHandle(forWritingAtPath: u) { fcntl(h.fileDescriptor, F_FULLFSYNC); try? h.close() }
        }
    }
    log("pid=\(getpid()) mach=\(mach_absolute_time()) maxCtxId=\(ctx)")
}
if seco {
    let img = imagem(1, 1200, 1600)
    let d = CGImageDestinationCreateWithURL(URL(fileURLWithPath: saida + "/amostra.png") as CFURL, "public.png" as CFString, 1, nil)!
    CGImageDestinationAddImage(d, img, nil); CGImageDestinationFinalize(d); log("seco: amostra.png gerada")
    // formato da linha de erro de MTLCommandBuffer com um erro SINTETICO (nenhum Metal usado): dominio/codigo de MTLCommandBufferError (3 = pageFault)
    registraErroCB(mach_absolute_time(), "sintetico", "fila-sintetica", 4, NSError(domain: "MTLCommandBufferErrorDomain", code: 3, userInfo: [NSLocalizedDescriptionKey: "Invalid Resource (00000009:page fault)\nsegunda linha"]), 0xdead)
    resumoCB(); exit(0)
}
// no prazo estourado: foto das proprias pilhas antes de sair
func autoAmostra() {
    let arq = saida + "/sample-self-\(carimbo).txt"
    let p = Process(); p.executableURL = URL(fileURLWithPath: "/usr/bin/sample"); p.arguments = ["\(getpid())", "3", "-file", arq]
    p.standardOutput = FileHandle.nullDevice; p.standardError = FileHandle.nullDevice
    do { try p.run() } catch { log("sample falhou: \(error)"); return }
    let lim = Date().addingTimeInterval(20)
    while p.isRunning && Date() < lim { Thread.sleep(forTimeInterval: 0.2) }
    if p.isRunning { p.terminate(); log("sample: prazo estourado") }
    if let h = FileHandle(forWritingAtPath: arq) { fcntl(h.fileDescriptor, F_FULLFSYNC); try? h.close(); log("sample proprio: \(arq)") }
}
instalaGanchosCB()
let fim = Date().addingTimeInterval(segundos)
let vigia = Thread { while Date() < fim.addingTimeInterval(30) { if let h = novoHang() { log("HANG: \(h); parando"); resumoCB(); exit(3) }; Thread.sleep(forTimeInterval: 1) } ; log("prazo estourado (chamada presa?) mach=\(mach_absolute_time())"); resumoCB(); autoAmostra(); exit(4) }
vigia.start()
await withTaskGroup(of: Void.self) { g in
    for p in 0..<paralelo {
        g.addTask {
            var n = 0
            while Date() < fim && novoHang() == nil {
                let (w, h) = tamanhos[(n + p) % tamanhos.count]
                let img = imagem(n * 8 + p, w, h); let t0 = Date()
                log("t\(p) it=\(n) \(w)x\(h) inicio pid=\(getpid()) tid=\(tid()) mach=\(mach_absolute_time())")
                do { let r = try await RecognizeDocumentsRequest().perform(on: img); log("t\(p) it=\(n) fim \(Int(-t0.timeIntervalSinceNow * 1000)) ms docs=\(r.count) tid=\(tid()) mach=\(mach_absolute_time())") }
                catch { log("t\(p) it=\(n) erro \(error) tid=\(tid()) mach=\(mach_absolute_time())"); return }
                n += 1
            }
        }
    }
}
resumoCB()
if let h = novoHang() { log("HANG: \(h)"); exit(3) }
log("fim sem gpuRestart")
