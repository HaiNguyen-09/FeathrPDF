# FeathrPDF

A lightweight, native 64-bit Windows PDF reader and editor built with C++, Win32, Direct2D, and PDFium.
Made using Antigravity Hydrogen

---

## Features

### Reading & Navigation
- **GPU-Accelerated Rendering:** Uses Direct2D (`d2d1`) with high-zoom tile caching (`> 150%` zoom) for smooth scrolling and crisp zooming up to 600%.
- **Low Memory Footprint:** Trims off-screen page caches and process working set memory automatically during idle periods.
- **Middle-Click Hand Panning:** Drag with the middle mouse button to pan the document in any tool mode without switching tools.
- **Resizable Thumbnail Sidebar:** Drag the sidebar edge to scale page previews, with an interactive red viewport minimap, multi-select, drag-to-reorder, rotate, copy/paste, and delete.
- **Auto-Resume & Dark Mode:** Automatically restores your last page, scroll offset, zoom level, and sidebar width per document, with full Dark/Light theme support.

### Selection & Annotations
- **Unified Text Selection:** Left-click and drag across single or multiple pages to select text (including multi-line paragraphs and equations) with **Ctrl+C** copy or **Right-Click → Copy / Highlight Selection**.
- **Embedded Image Copy:** Click, drag across, or right-click images inside a PDF to select them and copy full-resolution bitmaps to the clipboard (**Ctrl+C** or **Right-Click → Copy Image**).
- **Text-Aware & Free-Form Highlighter (`H`):** Snaps cleanly to PDF text lines with Multiply blending so text stays sharp, or toggle **Highlight everywhere** / **Free-form highlight** for scanned pages and lasso regions.
- **Pen (`P`) & Stroke Eraser (`E`):** Draw continuous ink strokes across single or multiple pages with customizable size (1–25px), opacity (10–100%), quick color presets, and full HSV/RGB/HEX color picker; erase whole strokes cleanly without affecting PDF content.
- **Unlimited Undo/Redo:** Full `Ctrl+Z` / `Ctrl+Y` history for annotations and page edits.

### File Management & Printing
- **Smart File Opening:** Opening a file replaces the current document (prompting to save unsaved changes); hold `Shift` while opening (`Shift+Ctrl+O` or `Shift` + Open) to open in a new window. **Recent Files** opens in a new window automatically.
- **Page Extraction & Merging:** Insert/append external PDFs, insert blank pages, and export selected pages to PDF or high-DPI JPG images.
- **Native Print Dialog (`Ctrl+P`):** Supports custom page ranges (`1-5 ; 8`), odd/even subsets, reverse print, paper sizes (A4, Letter, Legal, A3, A5), orientation, pages-per-sheet (1–16), and copies.

---

## Build & Packaging

### 1. Build Application
```cmd
build.bat
```
Compiles `FeathrPDF.exe` and the Windows Explorer thumbnail provider `pdfthumb.dll` into the root and `dist\FeathrPDF\`.

### 2. Build Installer
```cmd
build_installer.bat
```
Packages `FeathrPDF_Setup.exe` via NSIS (`installer.nsi`) or Inno Setup (`installer.iss`) with optional Desktop/Start Menu shortcuts, `.pdf` file association, and Windows Explorer thumbnail registration.
