const vscode = require("vscode");
const { execFile } = require("child_process");
const fs = require("fs");
const path = require("path");

function resolveCompiler(docUri) {
  const configured = vscode.workspace
    .getConfiguration("arcc")
    .get("compilerPath", "arcc");
  if (configured !== "arcc") return configured;

  const folder = vscode.workspace.getWorkspaceFolder(docUri);
  if (folder) {
    const exeName = process.platform === "win32" ? "arcc.exe" : "arcc";
    for (const rel of [exeName, path.join("bin", exeName)]) {
      const localBin = path.join(folder.uri.fsPath, rel);
      if (fs.existsSync(localBin)) return localBin;
    }
  }
  return "arcc";
}

function runDiagnostics(doc, collection) {
  if (doc.languageId !== "arcc" || doc.uri.scheme !== "file") return;

  const compiler = resolveCompiler(doc.uri);
  const filePath = doc.uri.fsPath;
  const cwd = path.dirname(filePath);

  execFile(compiler, [filePath, "--check", "-Wall"], { cwd }, (err, _stdout, stderr) => {
    if (err && err.code === "ENOENT") {
      vscode.window.setStatusBarMessage(`Arc-C: compiler '${compiler}' not found`, 5000);
      return;
    }

    const openDocs = new Map(
      vscode.workspace.textDocuments.map((d) => [d.uri.fsPath, d])
    );

    const byFile = new Map();
    const seenOnLine = new Map();

    const pushDiag = (targetPath, lineNum, colNum, severity, message, nextOccurrence = false) => {
      const resolved = path.isAbsolute(targetPath)
        ? targetPath
        : path.resolve(cwd, targetPath);
      const line = Math.max(0, lineNum - 1);
      let col = Math.max(0, colNum - 1);
      let endCol = col + 100;

      const targetDoc = openDocs.get(resolved);
      if (targetDoc && line < targetDoc.lineCount) {
        const lineText = targetDoc.lineAt(line).text;
        const identMatch = message.match(/'([A-Za-z_][A-Za-z0-9_]*)'/);
        if (identMatch) {
          const ident = identMatch[1];
          if (!nextOccurrence && lineText.slice(col, col + ident.length) === ident) {
            endCol = col + ident.length;
          } else {
            const regex = new RegExp(`\\b${ident}\\b`, "g");
            const occKey = `${resolved}:${line}:${ident}`;
            const skipCount = nextOccurrence ? (seenOnLine.get(occKey) || 0) : 0;
            let found = null;
            for (let m = 0; m <= skipCount; m++) {
              found = regex.exec(lineText);
              if (!found) break;
            }
            if (found) {
              col = found.index;
              endCol = col + ident.length;
              if (nextOccurrence) seenOnLine.set(occKey, skipCount + 1);
            } else {
              col = targetDoc.lineAt(line).firstNonWhitespaceCharacterIndex;
              endCol = lineText.length;
            }
          }
        } else {
          col = targetDoc.lineAt(line).firstNonWhitespaceCharacterIndex;
          endCol = lineText.length;
        }
      }

      const range = new vscode.Range(line, col, line, endCol);
      const diag = new vscode.Diagnostic(range, message, severity);
      diag.source = "arcc";

      if (!byFile.has(resolved)) byFile.set(resolved, []);
      byFile.get(resolved).push(diag);
    };

    const lines = (stderr || "").split(/\r?\n/);
    for (let i = 0; i < lines.length; i++) {
      const rawLine = lines[i];

      // 1. C compiler diagnostics mapped back to .ac via #line (handles wrapped lines)
      const ccMatch = rawLine.match(
        /^(.+?):(\d+):(?:(\d+):)?\s*(fatal error|error|warning|note):\s*(.*)$/
      );
      if (ccMatch) {
        const [, file, lineStr, colStr, level] = ccMatch;
        let msg = ccMatch[5].trim();
        if (!msg && i + 1 < lines.length) {
          msg = lines[i + 1].trim();
          i += 1;
        }
        if (!file.endsWith(".ac")) continue;
        const severity =
          level === "warning"
            ? vscode.DiagnosticSeverity.Warning
            : level === "note"
            ? vscode.DiagnosticSeverity.Information
            : vscode.DiagnosticSeverity.Error;
        pushDiag(file, Number(lineStr), Number(colStr || 1), severity, msg || level);
        continue;
      }

      // 2. Arc-C loader/module errors: "path/file.ac:12: message"
      const arccFileMatch = rawLine.match(/^(.+\.ac):(\d+):\s*(.+)$/);
      if (arccFileMatch) {
        const [, file, lineStr, msg] = arccFileMatch;
        pushDiag(file, Number(lineStr), 1, vscode.DiagnosticSeverity.Error, msg, true);
        continue;
      }

      // 3. Arc-C lexer errors: "Line 12: message"
      const arccLineMatch = rawLine.match(/^Line\s+(\d+):\s*(.+)$/);
      if (arccLineMatch) {
        const [, lineStr, msg] = arccLineMatch;
        pushDiag(filePath, Number(lineStr), 1, vscode.DiagnosticSeverity.Error, msg, true);
      }
    }

    collection.clear();
    for (const [targetPath, diags] of byFile.entries()) {
      collection.set(vscode.Uri.file(targetPath), diags);
    }
  });
}

function activate(context) {
  const collection = vscode.languages.createDiagnosticCollection("arcc");
  context.subscriptions.push(collection);

  context.subscriptions.push(
    vscode.workspace.onDidOpenTextDocument((doc) => runDiagnostics(doc, collection)),
    vscode.workspace.onDidSaveTextDocument((doc) => runDiagnostics(doc, collection)),
    vscode.workspace.onDidCloseTextDocument((doc) => collection.delete(doc.uri))
  );

  if (vscode.window.activeTextEditor) {
    runDiagnostics(vscode.window.activeTextEditor.document, collection);
  }
}

function deactivate() {}

module.exports = { activate, deactivate };