chunks = []
while True:
    chunks.append(bytearray(50 * 1024 * 1024))
    print(f"allocated {len(chunks) * 50} MB")
