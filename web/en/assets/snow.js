// Falling snow behind the page content in winter (December to February by the visitor's clock).
(() => {
  if (![11, 0, 1].includes(new Date().getMonth())) return;
  const reducedMotion = matchMedia('(prefers-reduced-motion: reduce)');
  const canvas = document.createElement('canvas');
  const context = canvas.getContext('2d');
  if (!context) return;
  canvas.className = 'snow';
  canvas.setAttribute('aria-hidden', 'true');
  document.body.prepend(canvas);

  let width = 0, height = 0, flakes = [], frame = 0, last = 0;
  const newFlake = () => {
    const depth = Math.random(); // 0 is far (small, slow, faint), 1 is near
    return { x: Math.random() * width, y: Math.random() * height, radius: 0.8 + depth * 2,
      speed: 18 + depth * 37, sway: 6 + Math.random() * 14, phase: Math.random() * Math.PI * 2, alpha: 0.2 + depth * 0.4 };
  };
  const resize = () => {
    const scale = Math.min(devicePixelRatio || 1, 2);
    const oldWidth = width, oldHeight = height;
    width = innerWidth;
    height = innerHeight;
    canvas.width = Math.round(width * scale);
    canvas.height = Math.round(height * scale);
    context.setTransform(scale, 0, 0, scale, 0, 0);
    context.fillStyle = '#f4efe4';
    for (const flake of flakes) { flake.x *= width / oldWidth; flake.y *= height / oldHeight; }
    const count = Math.min(140, Math.round(width * height / 9000));
    flakes.length = Math.min(flakes.length, count);
    while (flakes.length < count) flakes.push(newFlake());
  };
  const draw = now => {
    // A hidden tab gets no frames: limit the step so the snow continues where it stopped.
    const step = Math.min((now - last) / 1000, 0.05);
    last = now;
    context.clearRect(0, 0, width, height);
    for (const flake of flakes) {
      flake.y += flake.speed * step;
      flake.phase += step * 0.8;
      if (flake.y > height + 4) { flake.y = -4; flake.x = Math.random() * width; }
      context.globalAlpha = flake.alpha;
      context.beginPath();
      context.arc(flake.x + Math.sin(flake.phase) * flake.sway, flake.y, flake.radius, 0, Math.PI * 2);
      context.fill();
    }
    frame = requestAnimationFrame(draw);
  };
  const update = () => {
    cancelAnimationFrame(frame);
    canvas.hidden = reducedMotion.matches;
    if (reducedMotion.matches) return;
    last = performance.now();
    frame = requestAnimationFrame(draw);
  };
  resize();
  addEventListener('resize', resize);
  reducedMotion.addEventListener?.('change', update);
  update();
})();
