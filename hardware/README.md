# Hardware for Function Generator, Oscilloscope Hardware

These are or will be folders and files for:   
Enclosure  
PWA subassembly  
Carton and other items.  





| **Assembly Level** | **Scope** | **Where It Lives** | **How It's Managed** |
| :--- | :--- | :--- | :--- |
| **Level 1: PWA** (Printed Wiring Assembly) | Bare PCB + SMD/THT soldered components | **KiCad Schematic** (`.kicad_sch`) | Controlled by KiCad symbol fields (`MPN`, `LCSC Part #`, `DNP`). Exported automatically by KiBot/Fabrication Toolkit. |
| **Level 2: Sub-Assemblies** | Custom wire harnesses, pre-flashed modules, heatsinks | **Separate KiCad project** (for harnesses) or **YAML/CSV manifest** | Treated as a single line-item part number in the Top-Level BOM. |
| **Level 3: Top-Level / Box Build** | Finished PWA + enclosure, screws, cables, manual, shipping carton | **Version-controlled CSV/YAML file** in repo (e.g., `bom/top_level_bom.csv`) | Merged with the KiCad PWA BOM during your CI/CD build via a Python script or [KiCost](https://kicad.info). |
