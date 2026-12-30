// Opens .uwu files from this computer. Nothing is uploaded.
const worker = new Worker('worker.js', { type: 'module' });
const [image, info, save] = ['image', 'info', 'save'].map((id) => document.getElementById(id));
let latest = 0;
let name = '';
let blobUrl = '';

async function open(file) {
  if (!file) return;
  const id = ++latest;
  name = file.name;
  info.textContent = `Opening ${name}...`;
  try {
    const buffer = await file.arrayBuffer();
    if (id === latest) worker.postMessage({ id, buffer }, [buffer]);
  } catch (err) {
    info.textContent = `Could not read ${name}: ${err.message}`;
  }
}

worker.onmessage = async ({ data }) => {
  if (data.id !== latest) return;
  image.hidden = save.hidden = true;
  if (data.error) {
    info.textContent = `Could not open ${name}: ${data.error}`;
    return;
  }
  URL.revokeObjectURL(blobUrl);
  blobUrl = URL.createObjectURL(data.blob);
  image.src = save.href = blobUrl;
  const jpeg = data.blob.type === 'image/jpeg';
  save.textContent = jpeg ? 'Save as JPEG (original file)' : 'Save as PNG';
  save.download = name.replace(/\.uwu$/i, '') + (jpeg ? '.jpg' : '.png');
  try {
    await image.decode();
    info.textContent = `${name}: ${image.naturalWidth} x ${image.naturalHeight}`;
    image.hidden = save.hidden = false;
  } catch {
    info.textContent = `Could not show ${name}`;
  }
};
worker.onerror = () => { info.textContent = 'The decoder could not start.'; };

document.getElementById('file').addEventListener('change', (e) => open(e.target.files[0]));
document.addEventListener('dragover', (e) => e.preventDefault());
document.addEventListener('drop', (e) => {
  e.preventDefault();
  open(e.dataTransfer.files[0]);
});
