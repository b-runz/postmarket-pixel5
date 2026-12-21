#!/usr/bin/env python3
import sys
import struct
import os

MAGIC = b'\xd7\xb7\xab\x1e'

def create(out_file, dtbo_files, entries_file=None):
    if entries_file:
        with open(entries_file, 'r') as ef:
            lines = [line.strip() for line in ef if line.strip()]
        entries = []
        for line in lines:
            parts = line.split(',')
            entries.append(tuple(map(int, parts)))
    else:
        num_entries = len(dtbo_files)
        entries = []
        current_offset = 20 + num_entries * 24
        for i, f in enumerate(dtbo_files):
            with open(f, 'rb') as fb:
                size = len(fb.read())
            padded_size = (size + 4095) // 4096 * 4096
            entries.append((current_offset, padded_size, i, 0, 0))
            current_offset += padded_size

    num_entries = len(entries)
    header = MAGIC + b'\x00' * 12 + struct.pack('>I', num_entries)
    
    # To handle arbitrary offsets and potentially large images, 
    # we'll first find the required size.
    max_offset = 20 + num_entries * 24
    for offset, size, _, _, _ in entries:
        if offset + size > max_offset:
            max_offset = offset + size
            
    image_data = bytearray(max_offset)
    
    # 1. Write header
    image_data[0:20] = header
    
    # 2. Write entries
    for i, entry in enumerate(entries):
        base = 20 + i * 24
        offset, size, dtbo_id, rev, custom = entry
        e_bytes = struct.pack('>IIIII', offset, size, dtbo_id, rev, custom)
        image_data[base:base+20] = e_bytes
        # The rest of the 24 bytes are already 0
        
    # 3. Write DTBO contents
    if entries_file:
        for i, f in enumerate(dtbo_files):
            offset, size, _, _, _ = entries[i]
            if size > 0:
                with open(f, 'rb') as fb:
                    content = fb.read()
                    if len(content) != size:
                        print(f"Warning: {f} size {len(content)} != {size}")
                    image_data[offset:offset+len(content)] = content
    else:
        # Sequential placement (already calculated offsets in entries)
        for i, f in enumerate(dtbo_files):
            offset, size, _, _, _ = entries[i]
            with open(f, 'rb') as fb:
                content = fb.read()
                image_data[offset:offset+len(content)] = content
                # Pad the rest of the entry's size with zeros
                if len(content) < size:
                    image_data[offset+len(content):offset+size] = b'\x00' * (size - len(content))
                
    with open(out_file, 'wb') as f:
        f.write(image_data)

def dump(img_file, out_dir):
    if not os.path.exists(out_dir):
        os.makedirs(out_dir)
        
    with open(img_file, 'rb') as f:
        data = f.read()
        
    if data[0:4] != MAGIC:
        print("Invalid magic")
        return
    
    num_entries = struct.unpack('>I', data[16:20])[0]
    print(f"Number of entries: {num_entries}")
    
    entries_txt = []
    for i in range(num_entries):
        idx = 20 + i * 24
        if idx + 24 > len(data): break
        
        offset, size, dtbo_id, rev, custom = struct.unpack('>IIIII', data[idx:idx+20])
        print(f"Entry {i}: offset={offset}, size={size}, id={dtbo_id}, rev={rev}, custom={custom}")
        entries_txt.append(f"{offset},{size},{dtbo_id},{rev},{custom}")
        
        if size > 0:
            dtbo_data = data[offset:offset+size]
            out_name = f"dtbo_{i}.img"
            with open(os.path.join(out_dir, out_name), 'wb') as out_f:
                out_f.write(dtbo_data)
        else:
            # Create an empty file so that indices match
            out_name = f"dtbo_{i}.img"
            with open(os.path.join(out_dir, out_name), 'wb') as out_f:
                pass

                
    with open(os.path.join(out_dir, "entries.txt"), 'w') as ef:
        ef.write("\n".join(entries_txt) + "\n")

def main():
    if len(sys.argv) < 2: return
    cmd = sys.argv[1]
    if cmd == "create":
        if len(sys.argv) < 4: return
        out_file = sys.argv[2]
        entries_file = None
        dtbo_files = []
        idx = 3
        if idx < len(sys.argv) and sys.argv[idx] == "--entries":
            entries_file = sys.argv[idx+1]
            idx += 2
        dtbo_files = sys.argv[idx:]
        create(out_file, dtbo_files, entries_file)
    elif cmd == "dump":
        dump(sys.argv[2], sys.argv[3])

if __name__ == "__main__":
    main()
